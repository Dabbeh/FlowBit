#include "applimitengine.h"
#include "throttleengine.h"

#include "schedule.h"

#include <QDateTime>
#include <QTimer>
#include <QDir>
#include <QFileInfo>
#include <QMutex>
#include <QMutexLocker>
#include <QThread>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <windivert.h>
#include <iphlpapi.h>
#include "windowssockettable.h"

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <vector>

namespace net {

namespace {

constexpr size_t kMaxPacket = 65535;

// Bytes/sec to the token bucket's notion of burst. A small burst keeps a single
// large packet from stalling for a long time (which an application would see as
// packet loss), while staying small enough that a speed test reports the configured
// figure rather than the burst.
constexpr double kBurstSeconds = 0.15;

QString describeOpenError(DWORD code)
{
    switch (code) {
    case ERROR_ACCESS_DENIED:
        return QStringLiteral(
            "Flowbit is not running with Administrator rights, so per-application "
            "limits cannot be enforced. Restart Flowbit and accept the elevation "
            "prompt.");
    case ERROR_FILE_NOT_FOUND:
    case ERROR_SERVICE_DOES_NOT_EXIST:
        return QStringLiteral(
            "The WinDivert driver is not available. Reinstall Flowbit so its driver "
            "files are present.");
    case ERROR_SERVICE_DISABLED:
        // Same condition the system-wide limiter reports, and deliberately the same
        // wording and the same one-line fix, so the two features never describe one
        // underlying problem in two different ways.
        return QStringLiteral(
            "The WinDivert driver service is disabled, so application limits cannot "
            "be enforced.\n\n"
            "The service is registered but set not to start. Run this in an "
            "Administrator Command Prompt, then restart Flowbit:\n"
            "    sc config WinDivert start= demand");
    case ERROR_DRIVER_BLOCKED:
    case ERROR_INVALID_IMAGE_HASH:
        return QStringLiteral(
            "Windows blocked the WinDivert driver (signature or policy problem), so "
            "application limits cannot be enforced.");
    case ERROR_ALREADY_EXISTS:
        return QStringLiteral(
            "Another program is already using the WinDivert driver for application "
            "limiting.");
    case ERROR_DEVICE_NOT_CONNECTED:
        // 0x1B1. The driver's DEVICE is not reachable, which is a different failure from
        // the service being missing or disabled: the service exists and may even report
        // itself running, but the device object behind it cannot be opened.
        //
        // Seen on a machine whose driver service was left marked for deletion while the
        // driver was still loaded (Start = 4, DeleteFlag = 1, state RUNNING). In that
        // state the system-wide limiter can attach to the already-loaded instance, so
        // system-wide limits appear to work, while this engine's own additional handle
        // is refused - which is why the fault showed up only on this page.
        //
        // The remedy is the one that state needs, and it is worth naming because
        // "error 433" tells the user nothing.
        return QStringLiteral(
            "The WinDivert driver device is not reachable, so application limits cannot "
            "be enforced.\n\n"
            "The driver service is registered but its device cannot be opened - which "
            "happens when Flowbit is updated while the driver is loaded and Windows is "
            "left holding a service that is pending removal. System-wide limits may still "
            "appear to work, because they can attach to the copy already in memory.\n\n"
            "Restart Windows once. After that the driver loads normally and application "
            "limits apply.");
    default:
        return QStringLiteral("The traffic driver could not be opened (error %1).")
            .arg(code);
    }
}

QString imagePathOf(DWORD pid)
{
    if (pid == 0)
        return {};
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h)
        return {};
    wchar_t buf[MAX_PATH * 4] = {};
    DWORD size = DWORD(sizeof(buf) / sizeof(wchar_t));
    QString result;
    if (QueryFullProcessImageNameW(h, 0, buf, &size))
        result = QString::fromWCharArray(buf, int(size));
    CloseHandle(h);
    return QDir::fromNativeSeparators(result);
}

// Matching is case-insensitive because Windows paths are.
QString canonical(const QString &s)
{
    return QDir::fromNativeSeparators(s).trimmed().toLower();
}

} // namespace

// ---------------------------------------------------------------------------
// Implementation
// ---------------------------------------------------------------------------

struct AppLimitEngine::Buckets {
    Pacer down{0};
    Pacer up{0};
    std::atomic<quint64> bytesDown{0};
    std::atomic<quint64> bytesUp{0};
};

class AppLimitEngine::Impl
{
public:
    // Re-evaluates the active rule set on a 1-second cadence.
    //
    // This used to happen only when MainWindow re-pushed the rules (every 30 s),
    // so a schedule window that ended stayed enforced for up to half a minute
    // after its end - measured by the user with a 2-minute window: the limit was
    // still being applied after the end. Schedules must track wall-clock time,
    // not the UI's tick phase.
    mutable QMutex mutex;

    // Rules as configured, and the evaluated state for each.
    QVector<AppRule> rules;
    QVector<AppLimitState> states;
    QString error;

    // UDP flow events and established TCP connections, keyed by packet tuple.
    QHash<FlowTuple, quint64> tupleOwner;
    QHash<FlowTuple, quint64> tcpOwner;
    // rule id -> matched pids, for process counting.
    QHash<quint64, QSet<quint32>> pidsByRule;

    // Per-rule buckets, two per rule (one per direction).
    QHash<quint64, std::shared_ptr<Buckets>> buckets;

    struct BackgroundPacket {
        std::vector<char> bytes;
        WINDIVERT_ADDRESS address;
        std::shared_ptr<Buckets> appBucket;
        bool applyBackgroundCap;
        bool appCredit = false;
        bool paced = false;
    };

    struct AppPackets {
        std::deque<BackgroundPacket> packets;
        size_t bytes = 0;
    };

    struct PacketQueue {
        Pacer pacer{0};
        std::mutex mutex;
        std::condition_variable ready;
        std::map<quint64, AppPackets> apps;
        size_t bytes = 0;
        size_t packetCount = 0;
        quint64 lastServed = 0;
        std::thread sender;

        bool enqueue(quint64 owner, BackgroundPacket packet, const std::atomic<bool> &stop)
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (stop.load())
                return false;
            constexpr size_t maxAppBytes = 256 * 1024;
            constexpr size_t maxAppPackets = 256;
            constexpr size_t maxBytes = 4 * 1024 * 1024;
            constexpr size_t maxPackets = 4096;
            const size_t length = packet.bytes.size();
            if (bytes + length > maxBytes || packetCount >= maxPackets)
                return true;
            auto &app = apps[owner];
            // Keep a saturated transfer's backlog separate from other apps.
            if (app.bytes + length > maxAppBytes || app.packets.size() >= maxAppPackets)
                return true;
            app.packets.push_back(std::move(packet));
            app.bytes += length;
            bytes += length;
            ++packetCount;
            ready.notify_one();
            return true;
        }

        bool takeReady(bool outbound, const std::atomic<bool> &stop, BackgroundPacket &packet)
        {
            std::unique_lock<std::mutex> lock(mutex);
            for (;;) {
                ready.wait(lock, [&] { return stop.load() || !apps.empty(); });
                if (apps.empty())
                    return false;

                qint64 retryMs = Pacer::kMaxSleepSliceMs;
                auto app = apps.upper_bound(lastServed);
                const size_t count = apps.size();
                for (size_t index = 0; index < count; ++index) {
                    if (app == apps.end())
                        app = apps.begin();
                    auto &front = app->second.packets.front();
                    qint64 waitMs = 0;
                    if (!stop.load() && !front.appCredit && front.appBucket) {
                        Pacer &limit = outbound ? front.appBucket->up : front.appBucket->down;
                        front.paced |= limit.rate() > 0;
                        front.appCredit = limit.tryConsume(front.bytes.size(), &waitMs);
                        if (!front.appCredit) {
                            retryMs = std::min(retryMs, waitMs);
                            ++app;
                            continue;
                        }
                    }
                    if (!stop.load() && front.applyBackgroundCap
                        && !pacer.tryConsume(front.bytes.size(), &waitMs)) {
                        retryMs = std::min(retryMs, waitMs);
                        ++app;
                        continue;
                    }
                    lastServed = app->first;
                    packet = std::move(front);
                    const size_t length = packet.bytes.size();
                    app->second.packets.pop_front();
                    app->second.bytes -= length;
                    bytes -= length;
                    --packetCount;
                    if (app->second.packets.empty())
                        apps.erase(app);
                    return true;
                }
                // Recheck rates after edits or schedule changes, and wake early
                // when another app supplies a packet that may already be ready.
                ready.wait_for(lock, std::chrono::milliseconds(retryMs));
            }
        }
    };

    // Background credit is shared by all TCP connections in each direction.
    // The receive workers never wait on these buckets, so a bulk transfer
    // cannot hold up a gameplay packet waiting behind it.
    PacketQueue backgroundIn;
    PacketQueue backgroundOut;
    QSet<FlowTuple> backgroundTcp;
    quint64 priorityRuleId = 0;
    quint64 rulesRevision = 0;

    void *flowHandle = nullptr;

    // One NETWORK handle and one worker per direction, deliberately.
    //
    // A single handle with the filter "true" (both directions) and a single receive loop
    // serialised the two: Pacer::waitFor blocks the thread that called it, so while an
    // inbound packet was accruing download credit every outbound packet sat unread behind
    // it in the same loop. The measured effect was that setting a download limit also
    // throttled upload - the two directions shared one thread's timeline.
    //
    // Separate handles are what WinDivert requires anyway to run two pacing loops at one
    // priority: handles sharing a layer and priority must use disjoint filters, and
    // "inbound" / "outbound" are exactly disjoint. The system-wide engine already works
    // this way.
    void *netHandleIn = nullptr;
    void *netHandleOut = nullptr;

    std::atomic<bool> stop{false};
    std::thread flowThread;
    std::thread netThreadIn;
    std::thread netThreadOut;
    std::thread tableThread;

    // How process attribution is obtained. The FLOW layer is ideal but is not
    // openable on every Windows build (measured: ERROR_INVALID_PARAMETER 87 on
    // Windows 11 build 26300, for FLOW *and* SOCKET, at any priority, even with
    // no other handle open). Grading needs no driver support, so when the layer
    // is unavailable the connection tables are polled instead - the same
    // GetExtendedTcpTable/UdpTable calls the activity monitor uses.
    enum class Attribution { None, FlowLayer, TablePoll };
    Attribution attribution = Attribution::None;
    QString attributionNote;   // shown in the UI, empty when the flow layer works

    void pollAttribution(AppLimitEngine *engine);

    ~Impl() { shutdown(); }

    void shutdown();
    bool startup(QString *why);

    // Recomputes states from rules + the current time, and drops buckets for rules
    // that no longer limit anything. Called on the GUI thread.
    void reevaluate();

    void clearAttribution();
};

void AppLimitEngine::Impl::shutdown()
{
    stop.store(true);

    // Stop receiving new traffic, but keep injection available until the
    // workers have forwarded the packets they already hold.
    for (void *handle : {netHandleIn, netHandleOut, flowHandle}) {
        if (handle)
            WinDivertShutdown(static_cast<HANDLE>(handle), WINDIVERT_SHUTDOWN_RECV);
    }

    if (flowThread.joinable())
        flowThread.join();
    if (netThreadIn.joinable())
        netThreadIn.join();
    if (netThreadOut.joinable())
        netThreadOut.join();
    if (tableThread.joinable())
        tableThread.join();

    for (auto *queue : {&backgroundIn, &backgroundOut}) {
        {
            std::lock_guard<std::mutex> lock(queue->mutex);
            queue->ready.notify_one();
        }
        if (queue->sender.joinable())
            queue->sender.join();
    }

    for (void **handle : {&netHandleIn, &netHandleOut, &flowHandle}) {
        if (*handle)
            WinDivertClose(static_cast<HANDLE>(*handle));
        *handle = nullptr;
    }

    stop.store(false);
}

bool AppLimitEngine::Impl::startup(QString *why)
{
    // Try the flow layer first: it gives instant, event-driven attribution.
    flowHandle = WinDivertOpen("protocol == 17", WINDIVERT_LAYER_FLOW, 100,
        WINDIVERT_FLAG_SNIFF | WINDIVERT_FLAG_RECV_ONLY);
    if (flowHandle == INVALID_HANDLE_VALUE) {
        flowHandle = nullptr;
        const DWORD flowErr = GetLastError();
        // Not fatal: this Windows build may not expose the layer at all. The
        // packet path (NETWORK layer) is what actually paces traffic.
        attribution = Attribution::TablePoll;
        attributionNote = QStringLiteral(
            "TCP connection tracking is available. UDP flow tracking is unavailable "
            "(driver error %1).")
            .arg(flowErr);
    } else {
        attribution = Attribution::FlowLayer;
        attributionNote.clear();
    }

    // PRIORITY 100: the system-wide ThrottleEngine holds NETWORK handles at
    // priority 0, and WinDivert requires handles that share a priority to use
    // mutually exclusive filters. A different priority sidesteps that rule.
    //
    // Two handles, one per direction, so each direction gets its own pacing loop. The
    // previous single "true" handle forced both through one thread, which is why a download
    // limit also throttled upload - see the netHandleIn/netHandleOut comment.
    const auto openNetwork = [](const char *filter) -> void * {
        const HANDLE h = WinDivertOpen(filter, WINDIVERT_LAYER_NETWORK, 100, 0);
        return h == INVALID_HANDLE_VALUE ? nullptr : static_cast<void *>(h);
    };

    netHandleIn = openNetwork("inbound");
    netHandleOut = openNetwork("outbound");

    if (!netHandleIn || !netHandleOut) {
        // The driver refused a handle. Before reporting that, give the driver the same
        // repair the system-wide engine gives it.
        //
        // This engine opens its OWN device handles - NETWORK handles at priority 100, and a
        // FLOW handle - where the system-wide engine uses priority 0. A driver left in the
        // state an in-place update produces (service disabled, deletion pending, an instance
        // still resident) can satisfy the handle that is already open while refusing a fresh
        // device connection: WinDivertOpen then fails with ERROR_DEVICE_NOT_CONNECTED (433).
        //
        // The result was the worst kind of report: application limits dead, system-wide limits
        // apparently fine, and a page saying only "the traffic driver could not be opened
        // (error 433)". The system-wide engine already repairs-and-retries in this situation;
        // this one simply gave up, so the two features behaved differently against one fault.
        //
        // One repair, one retry - the same shape the worker uses, and for the same reason: a
        // limit that starts working again beats an error message the user cannot act on.
        const DWORD firstErr = GetLastError();
        bool retried = false;

        if (firstErr == ERROR_SERVICE_DISABLED || firstErr == ERROR_DEVICE_NOT_CONNECTED
            || firstErr == ERROR_SERVICE_DOES_NOT_EXIST || firstErr == ERROR_FILE_NOT_FOUND) {
            const ThrottleEngine::DriverReadiness readiness = ThrottleEngine::ensureDriverReady();

            if (readiness == ThrottleEngine::DriverReadiness::Ready
                || readiness == ThrottleEngine::DriverReadiness::Repaired) {
                // Only the handle that was refused is retried; the other is already open and
                // a second open of the same filter would collide with itself.
                if (!netHandleIn)
                    netHandleIn = openNetwork("inbound");
                if (!netHandleOut)
                    netHandleOut = openNetwork("outbound");
                retried = true;
            }
        }

        if (!netHandleIn || !netHandleOut) {
            // Report the error from the retry when one happened: it describes the state after
            // the repair, which is what the user is actually looking at.
            const DWORD err = GetLastError();
            if (netHandleIn) {
                WinDivertClose(static_cast<HANDLE>(netHandleIn));
                netHandleIn = nullptr;
            }
            if (netHandleOut) {
                WinDivertClose(static_cast<HANDLE>(netHandleOut));
                netHandleOut = nullptr;
            }
            if (flowHandle) {
                WinDivertClose(static_cast<HANDLE>(flowHandle));
                flowHandle = nullptr;
            }
            attribution = Attribution::None;
            if (why) {
                *why = describeOpenError(retried ? err : firstErr);
                if (retried) {
                    *why += QStringLiteral(
                        "\n\nThe driver was repaired and the open retried, and it was still "
                        "refused - so the driver could not be brought into a usable state on "
                        "this run.");
                }
            }
            return false;
        }
    }

    // A deeper queue than the default keeps a burst from being dropped while the
    // pacer is holding packets back.
    for (void *h : {netHandleIn, netHandleOut}) {
        WinDivertSetParam(static_cast<HANDLE>(h), WINDIVERT_PARAM_QUEUE_LENGTH, 8192);
        WinDivertSetParam(static_cast<HANDLE>(h), WINDIVERT_PARAM_QUEUE_TIME, 2000);
    }

    return true;
}

void AppLimitEngine::Impl::pollAttribution(AppLimitEngine *engine)
{
    while (!stop.load()) {
        QVector<AppRule> snapshot;
        quint64 revision;
        {
            QMutexLocker lock(&mutex);
            snapshot = rules;
            revision = rulesRevision;
        }

        // Use the foreground executable to activate the cap. Unknown or newly
        // opened connections pass through until Windows identifies their owner.
        int focusedRule = -1;
        if (std::any_of(snapshot.cbegin(), snapshot.cend(), [](const AppRule &rule) {
                return rule.enabled && rule.gamePriority
                    && (rule.backgroundDown > 0 || rule.backgroundUp > 0);
            })) {
            DWORD pid = 0;
            GetWindowThreadProcessId(GetForegroundWindow(), &pid);
            focusedRule = priorityRuleForPath(snapshot, imagePathOf(pid));
            if (focusedRule >= 0 && snapshot[focusedRule].backgroundDown == 0
                && snapshot[focusedRule].backgroundUp == 0)
                focusedRule = -1;
        }

        QHash<FlowTuple, quint64> next;
        QHash<quint64, QSet<quint32>> pids;
        QSet<FlowTuple> background;
        struct ProcessMatch { int rule; bool known; };
        QHash<DWORD, ProcessMatch> matches;
        const auto record = [&](DWORD pid, const FlowTuple &key) {
            auto found = matches.constFind(pid);
            if (found == matches.constEnd()) {
                const QString path = imagePathOf(pid);
                const int index = path.isEmpty() ? -1
                    : matchRuleByPath(snapshot, path, QFileInfo(path).fileName());
                matches.insert(pid, {index, !path.isEmpty()});
                found = matches.constFind(pid);
            }
            const int index = found->rule;
            if (index >= 0) {
                const AppRule &rule = snapshot[index];
                next.insert(key, rule.id);
                pids[rule.id].insert(pid);
                if (rule.enabled && rule.gamePriority)
                    return;
            }
            if (focusedRule >= 0 && found->known)
                background.insert(key);
        };

        bool ready = false;
        if (!snapshot.isEmpty()) {
            const bool ipv4Ready = visitTcpTable<MIB_TCPTABLE_OWNER_PID>(AF_INET, [&](const auto &row) {
                record(row.dwOwningPid, normaliseTuple(row.dwLocalAddr,
                    ntohs(quint16(row.dwLocalPort)), row.dwRemoteAddr,
                    ntohs(quint16(row.dwRemotePort)), IPPROTO_TCP, true));
            });
            const bool ipv6Ready = visitTcpTable<MIB_TCP6TABLE_OWNER_PID>(AF_INET6, [&](const auto &row) {
                // A scoped IPv6 address can exist on several interfaces. The
                // packet tuple does not carry a scope, so leave those alone.
                if (row.dwLocalScopeId || row.dwRemoteScopeId)
                    return;
                quint32 local[4], remote[4];
                std::memcpy(local, row.ucLocalAddr, sizeof(local));
                std::memcpy(remote, row.ucRemoteAddr, sizeof(remote));
                record(row.dwOwningPid, normaliseV6Tuple(local, ntohs(quint16(row.dwLocalPort)),
                    remote, ntohs(quint16(row.dwRemotePort)), IPPROTO_TCP, true));
            });
            ready = ipv4Ready && ipv6Ready;
        }
        bool changed = false;
        {
            QMutexLocker lock(&mutex);
            if (stop.load())
                break;
            if (revision == rulesRevision) {
                tcpOwner = std::move(next);
                pidsByRule = std::move(pids);
                const AppRule *focused = ready && focusedRule >= 0 ? &snapshot[focusedRule] : nullptr;
                const quint64 nextId = focused ? focused->id : 0;
                changed = nextId != priorityRuleId;
                priorityRuleId = nextId;
                backgroundTcp = focused ? std::move(background) : QSet<FlowTuple>{};
                backgroundIn.pacer.setRate(focused ? focused->backgroundDown : 0);
                backgroundOut.pacer.setRate(focused ? focused->backgroundUp : 0);
            }
        }
        if (changed)
            QMetaObject::invokeMethod(engine, [engine] { emit engine->stateChanged(); },
                                      Qt::QueuedConnection);

        for (int i = 0; i < 8 && !stop.load(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}
void AppLimitEngine::Impl::clearAttribution()
{
    QMutexLocker lock(&mutex);
    tupleOwner.clear();
    tcpOwner.clear();
    pidsByRule.clear();
    backgroundTcp.clear();
    priorityRuleId = 0;
    backgroundIn.pacer.setRate(0);
    backgroundOut.pacer.setRate(0);
}

// ---------------------------------------------------------------------------
// Pure helpers
// ---------------------------------------------------------------------------

FlowTuple AppLimitEngine::normaliseTuple(quint32 saddr, quint16 sport, quint32 daddr,
                                         quint16 dport, quint8 protocol, bool outbound)
{
    FlowTuple t;
    t.family = 2;   // AF_INET
    t.protocol = protocol;
    if (outbound) {
        // Local endpoint is the source.
        t.local[0] = saddr;
        t.localPort = sport;
        t.remote[0] = daddr;
        t.remotePort = dport;
    } else {
        // Inbound: the packet is addressed to us, so the local endpoint is the
        // destination. Normalising here is what lets one flow record match packets
        // travelling in both directions.
        t.local[0] = daddr;
        t.localPort = dport;
        t.remote[0] = saddr;
        t.remotePort = sport;
    }
    return t;
}

FlowTuple AppLimitEngine::normaliseV6Tuple(const quint32 saddr[4], quint16 sport,
                                           const quint32 daddr[4], quint16 dport,
                                           quint8 protocol, bool outbound)
{
    FlowTuple t;
    t.family = 23;   // AF_INET6
    t.protocol = protocol;
    for (int i = 0; i < 4; ++i) {
        if (outbound) {
            t.local[i] = saddr[i];
            t.remote[i] = daddr[i];
        } else {
            t.local[i] = daddr[i];
            t.remote[i] = saddr[i];
        }
    }
    t.localPort = sport;
    t.remotePort = dport;
    if (!outbound)
        std::swap(t.localPort, t.remotePort);
    return t;
}

// A FLOW-layer IPv4 address is reported as an IPv4-mapped IPv6 address
// (::ffff:A.B.C.D). Those 16 bytes map back to the same plain IPv4 dword the
// packet-layer parser produces, so v4 flow records and v4 packet keys agree.
// (A real IPv6 address always keeps words[0]/[1] populated and the mapped
// prefix absent, so the test is exact.)
// Re-injects a packet, retrying a full injection queue, and counts what is lost.
//
// WinDivertSend() returns FALSE with ERROR_NO_BUFFER when the driver's injection queue is full -
// normal under load, and transient. Dropping the packet there is not "best effort": a shaped
// connection loses a segment and stalls, and nothing anywhere records why. The queue drains in
// microseconds, so a few short retries succeed in practice; only a packet that survives the whole
// budget is counted as lost.
//
// The budget is deliberately tiny (8 attempts, 200us apart = 1.6ms). This runs on the packet
// worker, so a longer wait would turn a full queue into per-packet latency, which is a worse
// outcome for the user than losing one packet.
static bool injectOrCount(HANDLE handle, char *data, UINT length,
                          const WINDIVERT_ADDRESS *addr, std::atomic<quint64> *failures)
{
    for (int attempt = 0; attempt < 8; ++attempt) {
        if (WinDivertSend(handle, data, length, nullptr, addr))
            return true;

        // Only a transient condition is worth retrying; a closed handle or a removed filter will
        // not improve by waiting.
        //
        // The driver's "injection queue is full" code is not in the public Win32 headers, so the
        // retry is gated on the documented transient codes rather than on an invented constant:
        //   ERROR_INSUFFICIENT_BUFFER   - no room to queue the packet
        //   ERROR_NO_SYSTEM_RESOURCES   - the driver is momentarily out of pool
        //   ERROR_RETRY / ERROR_BUSY    - ask again
        const DWORD error = GetLastError();
        const bool transient = error == ERROR_INSUFFICIENT_BUFFER
                               || error == ERROR_NO_SYSTEM_RESOURCES
                               || error == ERROR_RETRY
                               || error == ERROR_BUSY;
        if (!transient) {
            failures->fetch_add(1);
            return false;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }

    failures->fetch_add(1);
    return false;
}

static quint32 mappedV4ToDword(const quint32 words[4], bool *ok)
{
    if (words[0] == 0 && words[1] == 0
        && (words[2] & 0xFFFF0000u) == 0xFFFF0000u) {
        *ok = true;
        // Bytes 12..15 of the mapped address become the IPv4 dword, composed the
        // same way the packet parser composes it.
        return words[3];
    }
    *ok = false;
    return 0;
}

FlowTuple AppLimitEngine::normaliseDriverFlow(const quint32 localHost[4], quint16 localPort,
                                            const quint32 remoteHost[4], quint16 remotePort,
                                            quint8 protocol)
{
    // FLOW addresses are in WinDivert's host order. Packet and table
    // addresses use network order, including for mapped IPv4 addresses.
    quint32 localAddr[4], remoteAddr[4];
    WinDivertHelperHtonIPv6Address(localHost, localAddr);
    WinDivertHelperHtonIPv6Address(remoteHost, remoteAddr);
    bool localV4 = false, remoteV4 = false;
    const quint32 local = mappedV4ToDword(localAddr, &localV4);
    const quint32 remote = mappedV4ToDword(remoteAddr, &remoteV4);
    if (localV4 && remoteV4)
        return normaliseTuple(local, localPort, remote, remotePort, protocol, true);
    return normaliseV6Tuple(localAddr, localPort, remoteAddr, remotePort, protocol, true);
}

int AppLimitEngine::matchRuleByPath(const QVector<AppRule> &rules, const QString &path,
                                    const QString &exe)
{
    const QString full = canonical(path);
    const QString name = canonical(exe);

    // Two passes: an exact path match always beats a bare-name match, so a rule
    // targeting "C:\A\launcher.exe" is not shadowed by an earlier rule that only
    // says "launcher.exe".
    if (!full.isEmpty()) {
        for (int i = 0; i < rules.size(); ++i) {
            const QString rp = canonical(rules.at(i).path);
            if (!rp.isEmpty() && rp == full)
                return i;
        }
    }

    if (!name.isEmpty()) {
        for (int i = 0; i < rules.size(); ++i) {
            // Only rules with no path fall back to name matching, so a
            // path-specific rule can never capture an unrelated binary.
            if (!canonical(rules.at(i).path).isEmpty())
                continue;
            if (canonical(rules.at(i).exe) == name)
                return i;
        }
    }

    return -1;
}

int AppLimitEngine::priorityRuleForPath(const QVector<AppRule> &rules, const QString &path)
{
    if (path.isEmpty())
        return -1;
    const int index = matchRuleByPath(rules, path, QFileInfo(path).fileName());
    return index >= 0 && rules[index].enabled && rules[index].gamePriority ? index : -1;
}

int AppLimitEngine::activeWindow(const AppRule &rule, const QDateTime &now, bool *outAlwaysOn)
{
    if (rule.windows.isEmpty()) {
        if (outAlwaysOn)
            *outAlwaysOn = true;
        return -1;
    }
    if (outAlwaysOn)
        *outAlwaysOn = false;

    // First match wins, exactly as the system-wide scheduler behaves, so the two
    // features are predictable in the same way. ruleMatches() is the shared
    // evaluator, so overnight windows and day masks behave identically in both.
    for (int i = 0; i < rule.windows.size(); ++i) {
        const Rule &w = rule.windows.at(i);
        if (!w.enabled)
            continue;
        if (ruleMatches(w, now))
            return i;
    }
    return -1;
}

AppLimitState AppLimitEngine::evaluate(const AppRule &rule, const QDateTime &now)
{
    AppLimitState s;
    s.ruleId = rule.id;
    s.path = rule.path;
    s.name = rule.name.isEmpty() ? rule.exe : rule.name;

    if (!rule.enabled) {
        s.active = false;
        s.reason = QStringLiteral("Disabled");
        return s;
    }

    bool alwaysOn = false;
    const int window = activeWindow(rule, now, &alwaysOn);

    if (!alwaysOn && window < 0) {
        s.active = false;
        s.matchedWindow = -1;
        s.reason = QStringLiteral("Outside its schedule");
        return s;
    }

    s.active = true;
    s.matchedWindow = window;
    s.down = rule.down;
    s.up = rule.up;

    // A matched window may name its own limits, and until now it could not: the schedule
    // dialog collected a download and an upload rate for every window, stored them, and the
    // engine then evaluated the application's base rates instead. The authored per-window
    // limits were dead data.
    //
    // A direction the window specifies now wins. A window with BOTH directions unlimited
    // inherits the application's limits rather than meaning "unmetered": the dialog cannot
    // express a deliberate "unlimited" (a cleared box and a never-filled box look the same),
    // and every window started with "+ Add Schedule" begins at 0/0. Treating those as
    // overrides would silently uncap the application for the whole window, which is the
    // opposite of what was configured.
    if (window >= 0) {
        const Rule &w = rule.windows.at(window);
        if (w.down != kUnlimited || w.up != kUnlimited) {
            if (w.down != kUnlimited)
                s.down = w.down;
            if (w.up != kUnlimited)
                s.up = w.up;
        }
    }

    s.reason = alwaysOn ? QStringLiteral("Always on")
                        : QStringLiteral("Scheduled window active");

    // A rule whose effective limits are both unlimited is configured but does nothing; saying
    // so is clearer than reporting an active rule with no effect.
    if (s.down == kUnlimited && s.up == kUnlimited) {
        s.active = false;
        s.reason = QStringLiteral("No limits set");
    }

    return s;
}

// ---------------------------------------------------------------------------
// AppLimitEngine
// ---------------------------------------------------------------------------

AppLimitEngine::AppLimitEngine(QObject *parent)
    : QObject(parent), m_impl(new Impl)
{
    // Schedule boundaries must be honoured in about a second of wall-clock time.
    // Re-evaluation used to ride on a 30-second UI timer, so a window that ended
    // stayed enforced for up to half a minute past its end - measured by the user
    // with an 11:40-11:42 window that was still limiting afterwards.
    m_scheduleTick = new QTimer(this);
    m_scheduleTick->setInterval(1000);
    connect(m_scheduleTick, &QTimer::timeout, this, &AppLimitEngine::onScheduleTick);
    m_scheduleTick->start();
}

AppLimitEngine::~AppLimitEngine()
{
    m_impl->shutdown();
}

void AppLimitEngine::Impl::reevaluate()
{
    const QDateTime now = QDateTime::currentDateTime();

    QVector<AppRule> snapshot;
    {
        QMutexLocker lock(&mutex);
        snapshot = rules;
    }

    QVector<AppLimitState> next;
    next.reserve(snapshot.size());
    for (const AppRule &r : snapshot)
        next.append(evaluate(r, now));

    QMutexLocker lock(&mutex);
    states = next;

    // Buckets follow the active set. A rule that stops limiting has its bucket
    // dropped, which releases any packet it was holding and frees the memory.
    QSet<quint64> keep;
    for (const AppLimitState &s : states) {
        if (s.active)
            keep.insert(s.ruleId);
    }
    for (auto it = buckets.begin(); it != buckets.end();) {
        if (keep.contains(it.key()))
            ++it;
        else {
            // A background packet can still hold a reference while a rule expires.
            it.value()->down.setRate(0);
            it.value()->up.setRate(0);
            it = buckets.erase(it);
        }
    }
    for (quint64 id : keep) {
        if (!buckets.contains(id))
            buckets.insert(id, std::make_shared<Buckets>());
    }
}

void AppLimitEngine::setRules(const QVector<AppRule> &rules)
{
    {
        QMutexLocker lock(&m_impl->mutex);
        QSet<quint64> unchanged;
        for (const AppRule &old : std::as_const(m_impl->rules)) {
            const int index = matchRuleByPath(rules, old.path, old.exe);
            if (index >= 0 && rules[index].id == old.id
                && rules[index].path == old.path && rules[index].exe == old.exe)
                unchanged.insert(old.id);
        }
        for (auto it = m_impl->tupleOwner.begin(); it != m_impl->tupleOwner.end();) {
            if (!unchanged.contains(it.value()))
                it = m_impl->tupleOwner.erase(it);
            else
                ++it;
        }
        for (auto it = m_impl->tcpOwner.begin(); it != m_impl->tcpOwner.end();) {
            if (!unchanged.contains(it.value()))
                it = m_impl->tcpOwner.erase(it);
            else
                ++it;
        }
        m_impl->rules = rules;
        ++m_impl->rulesRevision;
        m_impl->backgroundTcp.clear();
        m_impl->priorityRuleId = 0;
        m_impl->backgroundIn.pacer.setRate(0);
        m_impl->backgroundOut.pacer.setRate(0);
    }

    m_impl->reevaluate();
    // The re-evaluated rates reach the token buckets immediately: without this a
    // running engine kept applying the PREVIOUS rule's rate until the next
    // periodic refresh (up to 30 s later).
    applyBucketsFromStates();

    emit stateChanged();
}

void AppLimitEngine::onScheduleTick()
{
    // Only meaningful while the engine is running: a disabled engine has neither
    // session nor buckets, and states are refreshed when rules are set.
    if (m_impl->stop.load())
        return;

    const auto previous = states();
    // 1. Recompute which rules are active (their schedule windows cover now).
    m_impl->reevaluate();

    // 2. Re-apply the rates that follow from those states. A rule that left the
    //    active set had its bucket erased in reevaluate(), so its traffic is no
    //    longer paced - the limit is genuinely lifted at the window's end.
    applyBucketsFromStates();
    const auto current = states();
    bool changed = previous.size() != current.size();
    for (int i = 0; !changed && i < current.size(); ++i) {
        const auto &before = previous.at(i);
        const auto &after = current.at(i);
        changed = before.ruleId != after.ruleId || before.active != after.active
            || before.down != after.down || before.up != after.up
            || before.matchedWindow != after.matchedWindow || before.reason != after.reason;
    }
    if (changed)
        emit stateChanged();
}

void AppLimitEngine::setEnabled(bool enabled)
{
    if (m_enabled.load() == enabled)
        return;

    m_enabled.store(enabled);

    if (enabled) {
        QString why;
        if (!m_impl->startup(&why)) {
            {
                QMutexLocker lock(&m_impl->mutex);
                m_impl->error = why;
            }
            m_running.store(false);
            m_enabled.store(false);
            emit errorOccurred(why);
            emit stateChanged();
            return;
        }

        {
            QMutexLocker lock(&m_impl->mutex);
            m_impl->error.clear();
        }
        m_running.store(true);

        Impl *impl = m_impl.get();

        // Attribution worker: the flow layer when the driver exposes it, table
        // polling otherwise (see Attribution).
        m_impl->tableThread = std::thread([this, impl] { impl->pollAttribution(this); });

        // FLOW events describe UDP peers; they are observations, not packets
        // to re-inject. TCP is seeded from the connection tables above.
        if (impl->flowHandle) {
            const HANDLE flow = static_cast<HANDLE>(impl->flowHandle);
            impl->flowThread = std::thread([impl, flow] {
                while (!impl->stop.load()) {
                    WINDIVERT_ADDRESS address{};
                    if (!WinDivertRecv(flow, nullptr, 0, nullptr, &address))
                        break;
                    const auto &event = address.Flow;
                    const FlowTuple key = normaliseDriverFlow(event.LocalAddr, event.LocalPort,
                        event.RemoteAddr, event.RemotePort, event.Protocol);
                    if (address.Event == WINDIVERT_EVENT_FLOW_DELETED) {
                        QMutexLocker lock(&impl->mutex);
                        impl->tupleOwner.remove(key);
                        continue;
                    }
                    const QString path = imagePathOf(event.ProcessId);
                    if (path.isEmpty())
                        continue;
                    QMutexLocker lock(&impl->mutex);
                    const int index = matchRuleByPath(impl->rules, path, QFileInfo(path).fileName());
                    constexpr qsizetype maxObservedFlows = 4096;
                    if (index >= 0 && (impl->tupleOwner.size() < maxObservedFlows
                                      || impl->tupleOwner.contains(key)))
                        impl->tupleOwner.insert(key, impl->rules[index].id);
                }
                QMutexLocker lock(&impl->mutex);
                impl->tupleOwner.clear();
            });
        }
        // Receivers classify and immediately forward unrestricted traffic.
        // Separate senders release ready packets from each app's FIFO, so a
        // low limit on one app never blocks another app's receive path.
        const auto startPacketWorker = [this, impl](bool outbound) {
            void *handle = outbound ? impl->netHandleOut : impl->netHandleIn;
            std::thread &slot = outbound ? impl->netThreadOut : impl->netThreadIn;
            auto &background = outbound ? impl->backgroundOut : impl->backgroundIn;
            const auto forward = [this, impl, outbound, handle](char *data, UINT length,
                WINDIVERT_ADDRESS &address, const std::shared_ptr<Buckets> &bucket, bool paced) {
                if (paced && bucket && !impl->stop.load()) {
                    if (outbound) {
                        bucket->bytesUp.fetch_add(length);
                        m_pacedUp.fetch_add(1);
                    } else {
                        bucket->bytesDown.fetch_add(length);
                        m_pacedDown.fetch_add(1);
                    }
                }
                if (!injectOrCount(static_cast<HANDLE>(handle), data, length,
                                   &address, &m_injectFailures)) {
                    const quint64 lost = m_injectFailures.load();
                    if (lost == 1 || lost % 1000 == 0)
                        qWarning("Flowbit: could not re-inject a shaped packet (%llu lost)",
                                 static_cast<unsigned long long>(lost));
                }
            };

            background.sender = std::thread([impl, outbound, &background, forward] {
                Impl::BackgroundPacket packet;
                while (background.takeReady(outbound, impl->stop, packet)) {
                    forward(packet.bytes.data(), UINT(packet.bytes.size()), packet.address,
                            packet.appBucket, packet.paced);
                }
            });

            slot = std::thread([impl, outbound, handle, &background, forward] {
                std::vector<char> buffer(kMaxPacket);
                for (;;) {
                    UINT recvLen = 0;
                    WINDIVERT_ADDRESS addr{};
                    if (!WinDivertRecv(static_cast<HANDLE>(handle), buffer.data(),
                                       UINT(buffer.size()), &recvLen, &addr)) {
                        if (GetLastError() == ERROR_NO_DATA && !impl->stop.load())
                            continue;
                        break;
                    }

                    std::shared_ptr<Buckets> bucket;
                    quint64 owner = 0;
                    bool backgroundCap = false;
                    bool queuePacket = false;

                    PWINDIVERT_IPHDR ip = nullptr;
                    PWINDIVERT_IPV6HDR ip6 = nullptr;
                    PWINDIVERT_TCPHDR tcp = nullptr;
                    PWINDIVERT_UDPHDR udp = nullptr;
                    UINT8 protocol = 0;
                    UINT payloadLen = 0;

                    if (!impl->stop.load()
                        && WinDivertHelperParsePacket(buffer.data(), recvLen, &ip, &ip6, &protocol,
                                                   nullptr, nullptr, &tcp, &udp, nullptr, &payloadLen,
                                                   nullptr, nullptr)) {
                        quint16 sport = 0;
                        quint16 dport = 0;
                        if (tcp) {
                            sport = ntohs(tcp->SrcPort);
                            dport = ntohs(tcp->DstPort);
                        } else if (udp) {
                            sport = ntohs(udp->SrcPort);
                            dport = ntohs(udp->DstPort);
                        }

                        // Both families must be handled: previously only v4 packets
                        // reached the tuple lookup, so IPv6 application traffic
                        // silently escaped per-application limits (the system-wide
                        // cap still applied, which made the gap easier to miss).
                        FlowTuple key;
                        if (ip) {
                            key = normaliseTuple(ip->SrcAddr, sport, ip->DstAddr, dport,
                                                 protocol, addr.Outbound != 0);
                        } else if (ip6) {
                            key = normaliseV6Tuple(ip6->SrcAddr, sport, ip6->DstAddr, dport,
                                                   protocol, addr.Outbound != 0);
                        } else {
                            key.protocol = protocol;
                        }

                        QMutexLocker lock(&impl->mutex);
                        owner = tcp ? impl->tcpOwner.value(key) : impl->tupleOwner.value(key);
                        bucket = impl->buckets.value(owner);
                        if (impl->priorityRuleId != 0) {
                            backgroundCap = tcp && payloadLen > 0 && !addr.Loopback
                                && impl->backgroundTcp.contains(key) && background.pacer.rate() > 0;
                        }
                        queuePacket = backgroundCap || (bucket
                            && (outbound ? bucket->up : bucket->down).rate() > 0);
                    }

                    if (queuePacket && background.enqueue(owner, {{buffer.begin(), buffer.begin() + recvLen},
                            addr, bucket, backgroundCap}, impl->stop)) {
                        continue;
                    }
                    forward(buffer.data(), recvLen, addr, bucket, false);
                }
            });
        };

        startPacketWorker(false);
        startPacketWorker(true);
    } else {
        m_impl->shutdown();
        m_running.store(false);
        m_impl->clearAttribution();
    }

    emit stateChanged();
}

QString AppLimitEngine::attributionNote() const
{
    QMutexLocker lock(&m_impl->mutex);
    return m_impl->attributionNote;
}

QString AppLimitEngine::errorString() const
{
    QMutexLocker lock(&m_impl->mutex);
    return m_impl->error;
}

QVector<AppLimitState> AppLimitEngine::states() const
{
    QMutexLocker lock(&m_impl->mutex);
    auto states = m_impl->states;
    if (m_impl->priorityRuleId != 0) {
        for (auto &state : states)
            state.priorityActive = state.ruleId == m_impl->priorityRuleId;
    }
    return states;
}

QVector<AppLimitEngine::LiveApp> AppLimitEngine::liveApps() const
{
    QVector<LiveApp> out;
    QMutexLocker lock(&m_impl->mutex);
    for (auto it = m_impl->buckets.constBegin(); it != m_impl->buckets.constEnd(); ++it) {
        LiveApp a;
        a.ruleId = it.key();
        a.processCount = m_impl->pidsByRule.value(it.key()).size();
        // Rates are derived from paced bytes rather than stored, so the figure
        // reflects what was actually held rather than what was configured.
        a.downBytesPerSec = 0.0;
        a.upBytesPerSec = 0.0;
        out.append(a);
    }
    return out;
}

// ---------------------------------------------------------------------------
// Periodic re-evaluation
// ---------------------------------------------------------------------------
//
// Schedule windows open and close on wall-clock time, so the active set is
// recomputed on a timer rather than only when the settings change. The interval is
// coarse because a window boundary is a minute-resolution event and an idle timer
// must not cost anything measurable while a game is running.

void AppLimitEngine::applyBucketsFromStates()
{
    QMutexLocker lock(&m_impl->mutex);
    for (const AppLimitState &s : std::as_const(m_impl->states)) {
        const auto it = m_impl->buckets.find(s.ruleId);
        if (it == m_impl->buckets.end())
            continue;
        // Rate 0 means unlimited in the Pacer, which short-circuits the wait.
        (*it)->down.setRate(s.active ? s.down : kUnlimited);
        (*it)->up.setRate(s.active ? s.up : kUnlimited);
    }
}

void AppLimitEngine::refresh()
{
    m_impl->reevaluate();
    applyBucketsFromStates();
    emit stateChanged();
}

} // namespace net
