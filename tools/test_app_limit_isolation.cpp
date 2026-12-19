// Exercise the real receive and sender loops with a memory-only driver.
// No packets enter the Windows network stack and no elevation is needed.
#include "../src/applimitengine.h"
#include <QByteArray>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QThread>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <map>
#include <vector>
#include <winsock2.h>
#include <iphlpapi.h>
#include <windivert.h>

namespace {

struct Channel {
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<QByteArray> incoming;
    std::vector<int> sent;
    bool closed = false;
    bool outbound = false;
};

Channel inbound, outbound;

HANDLE fakeOpen(const char *filter, WINDIVERT_LAYER layer, INT16, UINT64)
{
    if (layer != WINDIVERT_LAYER_NETWORK) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    auto *channel = std::strcmp(filter, "outbound") == 0 ? &outbound : &inbound;
    channel->outbound = channel == &outbound;
    return channel;
}

BOOL fakeRecv(HANDLE handle, void *buffer, UINT capacity, UINT *length, WINDIVERT_ADDRESS *address)
{
    auto &channel = *static_cast<Channel *>(handle);
    std::unique_lock<std::mutex> lock(channel.mutex);
    channel.ready.wait(lock, [&] { return channel.closed || !channel.incoming.empty(); });
    if (channel.incoming.empty()) {
        SetLastError(ERROR_NO_DATA);
        return FALSE;
    }
    const QByteArray packet = channel.incoming.front();
    channel.incoming.pop_front();
    if (UINT(packet.size()) > capacity)
        return FALSE;
    std::memcpy(buffer, packet.data(), size_t(packet.size()));
    *length = UINT(packet.size());
    *address = {};
    address->Outbound = channel.outbound;
    return TRUE;
}

BOOL fakeSend(HANDLE handle, const void *data, UINT length, UINT *, const WINDIVERT_ADDRESS *)
{
    auto &channel = *static_cast<Channel *>(handle);
    std::lock_guard<std::mutex> lock(channel.mutex);
    channel.sent.push_back(static_cast<const unsigned char *>(data)[length - 1]);
    channel.ready.notify_all();
    return TRUE;
}

BOOL fakeShutdown(HANDLE handle, WINDIVERT_SHUTDOWN)
{
    auto &channel = *static_cast<Channel *>(handle);
    std::lock_guard<std::mutex> lock(channel.mutex);
    channel.closed = true;
    channel.ready.notify_all();
    return TRUE;
}

BOOL fakeClose(HANDLE) { return TRUE; }
BOOL fakeSetParam(HANDLE, WINDIVERT_PARAM, UINT64) { return TRUE; }

DWORD fakeTcpTable(void *buffer, DWORD *size, BOOL, ULONG family, TCP_TABLE_CLASS, ULONG)
{
    const DWORD needed = family == AF_INET ? sizeof(MIB_TCPTABLE_OWNER_PID)
                                          : sizeof(MIB_TCP6TABLE_OWNER_PID);
    if (!buffer || *size < needed) {
        *size = needed;
        return ERROR_INSUFFICIENT_BUFFER;
    }
    std::memset(buffer, 0, needed);
    if (family == AF_INET) {
        auto *table = static_cast<MIB_TCPTABLE_OWNER_PID *>(buffer);
        table->dwNumEntries = 1;
        auto &row = table->table[0];
        row.dwState = MIB_TCP_STATE_ESTAB;
        row.dwLocalAddr = htonl(0xc000020a);
        row.dwRemoteAddr = htonl(0xcb007114);
        row.dwLocalPort = htons(50000);
        row.dwRemotePort = htons(443);
        row.dwOwningPid = GetCurrentProcessId();
    }
    return NO_ERROR;
}

} // namespace

#define WinDivertOpen fakeOpen
#define WinDivertRecv fakeRecv
#define WinDivertSend fakeSend
#define WinDivertShutdown fakeShutdown
#define WinDivertClose fakeClose
#define WinDivertSetParam fakeSetParam
#define GetExtendedTcpTable fakeTcpTable
#include "../src/applimitengine.cpp"
#undef WinDivertOpen
#undef WinDivertRecv
#undef WinDivertSend
#undef WinDivertShutdown
#undef WinDivertClose
#undef WinDivertSetParam
#undef GetExtendedTcpTable

namespace {

template<class Predicate>
bool waitFor(Predicate ready, int timeout = 600)
{
    QElapsedTimer timer;
    timer.start();
    while (!ready() && timer.elapsed() < timeout)
        QThread::msleep(2);
    return ready();
}

QByteArray tcpPacket(bool send, bool limited, unsigned char tag)
{
    QByteArray packet(1064, char(tag));
    auto *ip = reinterpret_cast<WINDIVERT_IPHDR *>(packet.data());
    *ip = {};
    ip->Version = 4;
    ip->HdrLength = 5;
    ip->Length = htons(quint16(packet.size()));
    ip->TTL = 64;
    ip->Protocol = IPPROTO_TCP;
    ip->SrcAddr = htonl(send ? 0xc000020a : 0xcb007114);
    ip->DstAddr = htonl(send ? 0xcb007114 : 0xc000020a);
    auto *tcp = reinterpret_cast<WINDIVERT_TCPHDR *>(packet.data() + 20);
    *tcp = {};
    const quint16 local = limited ? 50000 : 50001;
    tcp->SrcPort = htons(send ? local : 443);
    tcp->DstPort = htons(send ? 443 : local);
    tcp->HdrLength = 5;
    tcp->Ack = 1;
    return packet;
}

QByteArray udpV6Packet(bool send, bool limited, unsigned char tag)
{
    QByteArray packet(560, char(tag));
    auto *ip = reinterpret_cast<WINDIVERT_IPV6HDR *>(packet.data());
    *ip = {};
    ip->Version = 6;
    ip->Length = htons(quint16(packet.size() - 40));
    ip->NextHdr = IPPROTO_UDP;
    ip->HopLimit = 64;
    const quint32 local[4] = {htonl(0x20010db8), 0, 0, htonl(1)};
    const quint32 remote[4] = {htonl(0x20010db8), 0, 0, htonl(2)};
    std::memcpy(ip->SrcAddr, send ? local : remote, sizeof(local));
    std::memcpy(ip->DstAddr, send ? remote : local, sizeof(local));
    auto *udp = reinterpret_cast<WINDIVERT_UDPHDR *>(packet.data() + 40);
    *udp = {};
    const quint16 port = limited ? 50000 : 50001;
    udp->SrcPort = htons(send ? port : 443);
    udp->DstPort = htons(send ? 443 : port);
    udp->Length = htons(quint16(packet.size() - 40));
    return packet;
}

void feed(Channel &channel, const QByteArray &packet)
{
    std::lock_guard<std::mutex> lock(channel.mutex);
    channel.incoming.push_back(packet);
    channel.ready.notify_all();
}

bool sent(Channel &channel, int tag)
{
    std::lock_guard<std::mutex> lock(channel.mutex);
    return std::find(channel.sent.begin(), channel.sent.end(), tag) != channel.sent.end();
}

} // namespace

int main(int argc, char **argv)
{
    using namespace net;
    QCoreApplication app(argc, argv);
    int failures = 0;
    const auto check = [&](bool ok, const char *message) {
        std::printf("%s %s\n", ok ? "PASS" : "FAIL", message);
        failures += !ok;
    };
    AppLimitEngine engine;
    AppRule steam;
    steam.id = 1;
    steam.path = QCoreApplication::applicationFilePath();
    steam.exe = QFileInfo(steam.path).fileName();
    steam.down = 1024;
    steam.up = 1024;
    engine.setRules({steam});
    engine.setEnabled(true);
    check(engine.isRunning(), "the production worker loops start against the memory driver");
    const auto flow = AppLimitEngine::normaliseTuple(htonl(0xc000020a), 50000,
        htonl(0xcb007114), 443, IPPROTO_TCP, true);
    check(waitFor([&] {
        QMutexLocker lock(&engine.m_impl->mutex);
        return engine.m_impl->tcpOwner.value(flow) == steam.id;
    }), "the Windows table result attributes only the limited app's connection");
    {
        const quint32 local[4] = {htonl(0x20010db8), 0, 0, htonl(1)};
        const quint32 remote[4] = {htonl(0x20010db8), 0, 0, htonl(2)};
        QMutexLocker lock(&engine.m_impl->mutex);
        engine.m_impl->tupleOwner.insert(AppLimitEngine::normaliseV6Tuple(local, 50000,
            remote, 443, IPPROTO_UDP, true), steam.id);
    }

    for (auto *channel : {&inbound, &outbound}) {
        feed(*channel, tcpPacket(channel->outbound, true, 11));
        feed(*channel, tcpPacket(channel->outbound, false, 22));
        check(waitFor([&] { return sent(*channel, 22); }, 250) && !sent(*channel, 11),
              "unrestricted traffic passes while the other app waits for credit");
        feed(*channel, udpV6Packet(channel->outbound, true, 55));
        feed(*channel, udpV6Packet(channel->outbound, false, 66));
        check(waitFor([&] { return sent(*channel, 66); }, 250) && !sent(*channel, 55),
              "unrestricted IPv6 UDP traffic passes while the limited UDP app waits");
    }

    steam.down = 1024 * 1024;
    steam.up = 1024 * 1024;
    engine.setRules({steam});
    check(waitFor([&] { return sent(inbound, 11) && sent(outbound, 11)
        && sent(inbound, 55) && sent(outbound, 55); }),
          "editing both speeds releases the already queued packets at the new rates");

    steam.enabled = false;
    engine.setRules({steam});
    steam.enabled = true;
    steam.down = 1;
    steam.up = 1;
    engine.setRules({steam});
    feed(inbound, tcpPacket(false, true, 33));
    feed(inbound, tcpPacket(false, true, 44));
    check(waitFor([&] {
        std::lock_guard<std::mutex> lock(engine.m_impl->backgroundIn.mutex);
        return engine.m_impl->backgroundIn.packetCount == 2;
    }), "limited packets stay in their own queue");
    check(!sent(inbound, 33), "a low speed holds the limited app's packet");
    steam.enabled = false;
    engine.setRules({steam});
    check(waitFor([&] { return sent(inbound, 33) && sent(inbound, 44); }),
          "disabling a rule releases its pending packets");
    {
        std::lock_guard<std::mutex> lock(inbound.mutex);
        const auto first = std::find(inbound.sent.begin(), inbound.sent.end(), 33);
        const auto second = std::find(inbound.sent.begin(), inbound.sent.end(), 44);
        check(first < second, "queued packets preserve their app's order");
    }
    engine.setEnabled(false);
    check(engine.injectionFailures() == 0, "the fixture forwards every accepted packet successfully");

    AppLimitEngine::Impl::PacketQueue queue;
    const auto slow = std::make_shared<AppLimitEngine::Buckets>();
    const auto fast = std::make_shared<AppLimitEngine::Buckets>();
    slow->down.setRate(1);
    std::atomic<bool> stop{false};
    queue.enqueue(1, {{1, 2, 3}, {}, slow, false}, stop);
    queue.enqueue(2, {{4, 5, 6}, {}, fast, false}, stop);
    std::thread deadline([&] {
        QThread::msleep(200);
        stop.store(true);
        queue.ready.notify_all();
    });
    AppLimitEngine::Impl::BackgroundPacket packet;
    check(queue.takeReady(false, stop, packet) && packet.bytes.front() == 4 && !stop.load(),
          "another capped app can send before a slow app is ready");
    deadline.join();
    check(queue.takeReady(false, stop, packet) && packet.bytes.front() == 1,
          "shutdown drains the slow app without waiting for credit");
    check(!queue.takeReady(false, stop, packet), "the drained queue terminates");
    check(!queue.enqueue(1, {{7}, {}, slow, false}, stop),
          "shutdown cannot strand a late packet in a stopped sender");

    AppLimitEngine::Impl::PacketQueue gaming;
    gaming.pacer.setRate(1000);
    const auto backgroundApp = std::make_shared<AppLimitEngine::Buckets>();
    backgroundApp->down.setRate(2000);
    stop.store(false);
    gaming.enqueue(1, {std::vector<char>(100, 9), {}, backgroundApp, true}, stop);
    gaming.enqueue(2, {{8}, {}, fast, false}, stop);
    QElapsedTimer priorityTime;
    priorityTime.start();
    check(gaming.takeReady(false, stop, packet) && packet.bytes.front() == 8,
          "a packet with no background cap passes the waiting background app");
    check(gaming.takeReady(false, stop, packet) && packet.bytes.front() == 9
              && priorityTime.elapsed() >= 80 && priorityTime.elapsed() < 500,
          "an app and background cap combine without charging app credit again on each retry");

    Pacer tiny(64);
    qint64 delay = 0;
    int bytes = 0;
    check(waitFor([&] {
        if (tiny.tryConsume(1, &delay))
            ++bytes;
        return bytes >= 4;
    }, 300), "frequent polling retains fractional credit at very low limits");
    std::printf("%d failures\n", failures);
    return failures ? 1 : 0;
}
