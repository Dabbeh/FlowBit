#include "connectionspage.h"

#include "applimitengine.h"
#include "appnames.h"
#include "processactions.h"
#include "processmenu.h"
#include "theme.h"

#include <QApplication>
#include <QClipboard>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QSet>
#include <QTableWidget>
#include <QVBoxLayout>

#include "windowssockettable.h"
#include <ws2tcpip.h>
#include <windivert.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <optional>
#include <thread>

namespace net {
namespace {

constexpr qsizetype kMaxSampleFlows = 4096;
constexpr qsizetype kMaxRecentPeers = 2048;
constexpr qsizetype kMaxRows = 256;
constexpr int kRecentMs = 10000;

struct Bytes {
    quint64 sent = 0;
    quint64 received = 0;
};

struct PacketSample {
    FlowTuple flow;
    UINT payload;
    bool sent;
};

std::optional<PacketSample> readPacket(const char *packet, UINT length, bool sent)
{
    PWINDIVERT_IPHDR ipv4 = nullptr;
    PWINDIVERT_IPV6HDR ipv6 = nullptr;
    PWINDIVERT_TCPHDR tcp = nullptr;
    PWINDIVERT_UDPHDR udp = nullptr;
    UINT payload = 0;
    if (!WinDivertHelperParsePacket(packet, length, &ipv4, &ipv6, nullptr,
        nullptr, nullptr, &tcp, &udp, nullptr, &payload, nullptr, nullptr)
        || payload == 0 || (!tcp && !udp) || (!ipv4 && !ipv6))
        return std::nullopt;
    const quint16 source = ntohs(tcp ? tcp->SrcPort : udp->SrcPort);
    const quint16 dest = ntohs(tcp ? tcp->DstPort : udp->DstPort);
    const quint8 protocol = tcp ? IPPROTO_TCP : IPPROTO_UDP;
    const FlowTuple flow = ipv4
        ? AppLimitEngine::normaliseTuple(ipv4->SrcAddr, source, ipv4->DstAddr, dest, protocol, sent)
        : AppLimitEngine::normaliseV6Tuple(ipv6->SrcAddr, source, ipv6->DstAddr, dest, protocol, sent);
    return PacketSample{flow, payload, sent};
}

FlowTuple udpSocket(FlowTuple flow)
{
    std::fill(std::begin(flow.remote), std::end(flow.remote), 0);
    flow.remotePort = 0;
    return flow;
}

struct SocketOwners {
    QHash<FlowTuple, DWORD> tcp;
    QHash<FlowTuple, DWORD> udp;

    void addUdp(const FlowTuple &socket, DWORD pid)
    {
        const auto existing = udp.constFind(socket);
        // A shared socket is ambiguous. Keep its remote traffic visible with
        // an unknown owner rather than assigning it to an arbitrary process.
        udp.insert(socket, existing != udp.constEnd() && existing.value() != pid ? 0 : pid);
    }

    DWORD owner(const FlowTuple &flow) const
    {
        if (flow.protocol == IPPROTO_TCP)
            return tcp.value(flow);
        FlowTuple socket = udpSocket(flow);
        const auto exact = udp.constFind(socket);
        std::fill(std::begin(socket.local), std::end(socket.local), 0);
        const auto any = udp.constFind(socket);
        if (exact == udp.constEnd())
            return any == udp.constEnd() ? 0 : any.value();
        if (any != udp.constEnd() && any.value() != exact.value())
            return 0;
        return exact.value();
    }
};

SocketOwners readOwners()
{
    SocketOwners owners;
    visitTcpTable<MIB_TCPTABLE_OWNER_PID>(AF_INET, [&](const auto &row) {
        owners.tcp.insert(AppLimitEngine::normaliseTuple(row.dwLocalAddr, ntohs(quint16(row.dwLocalPort)),
            row.dwRemoteAddr, ntohs(quint16(row.dwRemotePort)), IPPROTO_TCP, true), row.dwOwningPid);
    });
    visitTcpTable<MIB_TCP6TABLE_OWNER_PID>(AF_INET6, [&](const auto &row) {
        if (row.dwLocalScopeId || row.dwRemoteScopeId)
            return;
        quint32 local[4], remote[4];
        std::memcpy(local, row.ucLocalAddr, sizeof(local));
        std::memcpy(remote, row.ucRemoteAddr, sizeof(remote));
        owners.tcp.insert(AppLimitEngine::normaliseV6Tuple(local, ntohs(quint16(row.dwLocalPort)),
            remote, ntohs(quint16(row.dwRemotePort)), IPPROTO_TCP, true), row.dwOwningPid);
    });
    visitSocketTable<MIB_UDPTABLE_OWNER_PID>([](void *buffer, DWORD *size) {
        return GetExtendedUdpTable(buffer, size, FALSE, AF_INET, UDP_TABLE_OWNER_PID, 0);
    }, [&](const auto &row) {
        owners.addUdp(AppLimitEngine::normaliseTuple(row.dwLocalAddr, ntohs(quint16(row.dwLocalPort)),
            0, 0, IPPROTO_UDP, true), row.dwOwningPid);
    });
    visitSocketTable<MIB_UDP6TABLE_OWNER_PID>([](void *buffer, DWORD *size) {
        return GetExtendedUdpTable(buffer, size, FALSE, AF_INET6, UDP_TABLE_OWNER_PID, 0);
    }, [&](const auto &row) {
        if (row.dwLocalScopeId)
            return;
        quint32 local[4], remote[4]{};
        std::memcpy(local, row.ucLocalAddr, sizeof(local));
        owners.addUdp(AppLimitEngine::normaliseV6Tuple(local, ntohs(quint16(row.dwLocalPort)),
            remote, 0, IPPROTO_UDP, true), row.dwOwningPid);
    });
    return owners;
}

} // namespace

class ConnectionsPage::Capture {
public:
    struct Peer {
        QString executable;
        QString app;
        QString address;
        quint16 port;
        bool udp;
        Bytes bytes;
        qint64 lastSeen;
        ProcessIdentity process;
    };

    struct Snapshot {
        QHash<QString, Peer> peers;
        double intervalSeconds = 1;
    };

    explicit Capture(ConnectionsPage *page) : view(page) {}
    ~Capture() { stop(); }

    void start()
    {
        if (!sampler.joinable())
            sampler = std::thread([this] { samplePeriodically(); });
        if (receiver.joinable()) {
            if (error.load() == 0)
                return;
            receiver.join();
        }
        error.store(0);
        receiver = std::thread([this] { receive(); });
    }

    Snapshot snapshot()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return latest;
    }

    std::atomic<DWORD> error{0};

private:
    void receive()
    {
        // Observe copies before Flowbit's shaping handles. The page neither
        // diverts nor reinjects traffic and needs no configured app rule.
        const HANDLE opened = WinDivertOpen("!loopback and !impostor and (tcp or udp)",
            WINDIVERT_LAYER_NETWORK, 200, WINDIVERT_FLAG_SNIFF | WINDIVERT_FLAG_RECV_ONLY);
        if (opened == INVALID_HANDLE_VALUE) {
            error.store(GetLastError());
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (stopping.load()) {
                WinDivertClose(opened);
                return;
            }
            handle = opened;
        }

        DWORD failure = 0;
        std::vector<char> packet(65535);
        while (!stopping.load()) {
            WINDIVERT_ADDRESS address{};
            UINT length = 0;
            if (!WinDivertRecv(opened, packet.data(), UINT(packet.size()), &length, &address)) {
                failure = GetLastError();
                break;
            }
            const auto sample = readPacket(packet.data(), length, address.Outbound != 0);
            if (!sample)
                continue;
            std::lock_guard<std::mutex> lock(mutex);
            if (pending.size() >= kMaxSampleFlows && !pending.contains(sample->flow))
                continue;
            Bytes &bytes = pending[sample->flow];
            if (sample->sent)
                bytes.sent += sample->payload;
            else
                bytes.received += sample->payload;
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (handle != INVALID_HANDLE_VALUE)
                WinDivertClose(handle);
            handle = INVALID_HANDLE_VALUE;
        }
        error.store(failure);
    }

    void samplePeriodically()
    {
        QElapsedTimer clock;
        clock.start();
        qint64 sampledAt = 0;
        Snapshot sample;
        std::unique_lock<std::mutex> lock(mutex);
        while (!wake.wait_for(lock, std::chrono::seconds(1), [this] { return stopping.load(); })) {
            QHash<FlowTuple, Bytes> traffic;
            traffic.swap(pending);
            const qint64 now = clock.elapsed();
            lock.unlock();
            sample.intervalSeconds = qMax(1LL, now - sampledAt) / 1000.0;
            sampledAt = now;
            updatePeers(sample.peers, traffic, now);
            lock.lock();
            latest = sample;
            lock.unlock();
            QMetaObject::invokeMethod(view, [page = view] {
                if (page->isVisible())
                    page->renderRows();
            }, Qt::QueuedConnection);
            lock.lock();
        }
    }

    void stop()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping.store(true);
            if (handle != INVALID_HANDLE_VALUE && !WinDivertShutdown(handle, WINDIVERT_SHUTDOWN_RECV)) {
                WinDivertClose(handle);
                handle = INVALID_HANDLE_VALUE;
            }
        }
        wake.notify_one();
        if (receiver.joinable())
            receiver.join();
        if (sampler.joinable())
            sampler.join();
    }

    static void updatePeers(QHash<QString, Peer> &peers, const QHash<FlowTuple, Bytes> &traffic, qint64 now);

    ConnectionsPage *view;
    std::mutex mutex;
    std::condition_variable wake;
    QHash<FlowTuple, Bytes> pending;
    Snapshot latest;
    HANDLE handle = INVALID_HANDLE_VALUE;
    std::atomic<bool> stopping{false};
    std::thread receiver;
    std::thread sampler;
};

ConnectionsPage::ConnectionsPage(QWidget *parent)
    : QWidget(parent), m_capture(std::make_unique<Capture>(this)),
      m_filter(new QLineEdit(this)),
      m_status(new QLabel(this)), m_table(new QTableWidget(this))
{
    ProcessActions::shared();
    setObjectName(QStringLiteral("connectionsView"));
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    auto *controls = new QHBoxLayout;
    m_filter->setPlaceholderText(QStringLiteral("Filter by app, IP, or protocol"));
    m_filter->setClearButtonEnabled(true);
    auto *copy = new QPushButton(QStringLiteral("Copy IP"), this);
    copy->setObjectName(QStringLiteral("ghost"));
    copy->setEnabled(false);
    controls->addWidget(m_filter, 1);
    controls->addWidget(copy);
    layout->addLayout(controls);
    m_status->setObjectName(QStringLiteral("sub"));
    m_status->setWordWrap(true);
    layout->addWidget(m_status);
    m_table->setColumnCount(7);
    m_table->setHorizontalHeaderLabels({QStringLiteral("Application"), QStringLiteral("Remote IP"),
        QStringLiteral("Port"), QStringLiteral("Protocol"), QStringLiteral("Send"), QStringLiteral("Receive"),
        QStringLiteral("PID")});
    for (int column : {4, 5})
        m_table->horizontalHeaderItem(column)->setToolTip(QStringLiteral("Payload bytes per second"));
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->setAlternatingRowColors(true);
    m_table->verticalHeader()->hide();
    m_table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_table->setColumnWidth(0, 135);
    m_table->setColumnWidth(2, 58);
    m_table->setColumnWidth(3, 65);
    m_table->setColumnWidth(4, 92);
    m_table->setColumnWidth(5, 92);
    m_table->setColumnWidth(6, 70);
    m_table->setToolTip(QStringLiteral("Click a connection for process actions."));
    layout->addWidget(m_table, 1);
    connect(m_table, &QTableWidget::itemSelectionChanged, this, [this, copy] {
        copy->setEnabled(!m_table->selectedItems().isEmpty());
    });
    connect(copy, &QPushButton::clicked, this, [this] {
        if (const auto *item = m_table->item(m_table->currentRow(), 1))
            QApplication::clipboard()->setText(item->text());
    });
    connect(m_filter, &QLineEdit::textChanged, this, &ConnectionsPage::renderRows);
    connect(m_table, &QTableWidget::cellClicked, this, [this](int row, int) { showProcessMenu(row); });
    m_table->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_table, &QWidget::customContextMenuRequested, this, [this](const QPoint &point) {
        showProcessMenu(m_table->rowAt(point.y()));
    });
    // Let the main window's initial driver readiness check finish first.
    QMetaObject::invokeMethod(this, [this] { m_capture->start(); }, Qt::QueuedConnection);
}

ConnectionsPage::~ConnectionsPage() = default;

void ConnectionsPage::setAppFilter(const QString &app) { m_filter->setText(app); }

void ConnectionsPage::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    renderRows();
    if (m_capture->error.load() != 0)
        m_capture->start();
}

void ConnectionsPage::showProcessMenu(int row)
{
    const auto *item = m_table->item(row, 0);
    const auto *remote = m_table->item(row, 1);
    if (!item || !remote)
        return;
    const auto process = item->data(Qt::UserRole).value<ProcessIdentity>();
    const QString app = item->text();
    const QString address = remote->text();
    m_table->selectRow(row);
    net::showProcessMenu(this, {process}, app, address);
}

void ConnectionsPage::Capture::updatePeers(QHash<QString, Peer> &peers,
                                            const QHash<FlowTuple, Bytes> &traffic, qint64 now)
{
    for (auto it = peers.begin(); it != peers.end();) {
        if (now - it->lastSeen > kRecentMs && !ProcessActions::shared().isSuspended(it->process)) {
            it = peers.erase(it);
        } else {
            it->bytes = {};
            ++it;
        }
    }
    if (!traffic.isEmpty()) {
        const SocketOwners owners = readOwners();
        QHash<DWORD, ProcessIdentity> processes;
        for (auto it = traffic.cbegin(); it != traffic.cend(); ++it) {
            const auto &flow = it.key();
            wchar_t address[INET6_ADDRSTRLEN]{};
            if (!InetNtopW(flow.family, flow.remote, address, INET6_ADDRSTRLEN))
                continue;
            const QString remote = QString::fromWCharArray(address);
            const DWORD pid = owners.owner(flow);
            if (!processes.contains(pid))
                processes.insert(pid, ProcessActions::identify(pid));
            const auto process = processes.value(pid);
            const QString exe = QFileInfo(process.path).fileName();
            const QString key = QStringLiteral("%1|%2|%3|%4|%5|%6")
                .arg(exe.toLower()).arg(pid).arg(process.created).arg(flow.protocol)
                .arg(remote).arg(flow.remotePort);
            auto peer = peers.find(key);
            if (peer == peers.end()) {
                if (peers.size() >= kMaxRecentPeers)
                    continue;
                const QString app = !exe.isEmpty() ? friendlyAppName(exe)
                    : pid ? QStringLiteral("PID %1").arg(pid) : QStringLiteral("Unknown app");
                peer = peers.insert(key, {exe, app, remote, flow.remotePort,
                    flow.protocol == IPPROTO_UDP, {}, now, process});
                peer->process.pid = pid;
            }
            peer->lastSeen = now;
            peer->bytes.sent += it->sent;
            peer->bytes.received += it->received;
        }
    }
}

void ConnectionsPage::renderRows()
{
    const auto snapshot = m_capture->snapshot();
    const auto &peers = snapshot.peers;
    QStringList keys;
    const QString filter = m_filter->text().trimmed();
    for (auto it = peers.cbegin(); it != peers.cend(); ++it) {
        if (it->address.contains(filter, Qt::CaseInsensitive)
            || it->app.contains(filter, Qt::CaseInsensitive)
            || it->executable.contains(filter, Qt::CaseInsensitive)
            || QString::number(it->process.pid).contains(filter)
            || (it->udp ? QStringLiteral("UDP") : QStringLiteral("TCP")).contains(filter, Qt::CaseInsensitive))
            keys.append(it.key());
    }
    const qsizetype matches = keys.size();
    if (matches > kMaxRows) {
        const QSet<QString> visible(m_visibleKeys.cbegin(), m_visibleKeys.cend());
        std::partial_sort(keys.begin(), keys.begin() + kMaxRows, keys.end(),
            [&](const QString &a, const QString &b) {
                // Keep visible endpoints in place and fill free slots with the busiest peers.
                const bool firstVisible = visible.contains(a);
                const bool secondVisible = visible.contains(b);
                if (firstVisible != secondVisible)
                    return firstVisible;
                const auto &first = peers.constFind(a).value();
                const auto &second = peers.constFind(b).value();
                const quint64 firstTotal = first.bytes.sent + first.bytes.received;
                const quint64 secondTotal = second.bytes.sent + second.bytes.received;
                return firstTotal != secondTotal ? firstTotal > secondTotal : a < b;
            });
        keys.resize(kMaxRows);
    }
    // Keep endpoints in a predictable order even when their rates change.
    std::sort(keys.begin(), keys.end());

    const DWORD error = m_capture->error.load();
    QString status;
    if (error != 0) {
        status = error == ERROR_ACCESS_DENIED
            ? QStringLiteral("Run Flowbit as administrator to see live connections.")
            : QStringLiteral("Connection tracking stopped (WinDivert error %1). Reopen this page to retry.").arg(error);
    } else if (keys.isEmpty()) {
        status = filter.isEmpty() ? QStringLiteral("Waiting for TCP or UDP traffic…")
                                  : QStringLiteral("No recent connections match this filter.");
    } else {
        status = matches > kMaxRows ? QStringLiteral("Showing %1 of %2 recent endpoints.").arg(kMaxRows).arg(matches)
                                    : QStringLiteral("Recent endpoints: %1").arg(matches);
    }
    if (m_status->text() != status)
        m_status->setText(status);

    const bool orderChanged = keys != m_visibleKeys;
    const int currentRow = m_table->currentRow();
    const QString selectedKey = m_visibleKeys.value(currentRow);
    const int scrollPosition = m_table->verticalScrollBar()->value();
    if (orderChanged)
        m_table->setRowCount(int(keys.size()));
    for (int row = 0; row < m_table->rowCount(); ++row) {
        const auto &peer = peers.constFind(keys.at(row)).value();
        const QStringList values{peer.app, peer.address, QString::number(peer.port),
            peer.udp ? QStringLiteral("UDP") : QStringLiteral("TCP"),
            theme::formatBytesPerSec(peer.bytes.sent / snapshot.intervalSeconds),
            theme::formatBytesPerSec(peer.bytes.received / snapshot.intervalSeconds),
            peer.process.pid ? QString::number(peer.process.pid) : QStringLiteral("—")};
        for (int col = 0; col < values.size(); ++col) {
            auto *item = m_table->item(row, col);
            if (!item) {
                item = new QTableWidgetItem(values.at(col));
                item->setToolTip(item->text());
                m_table->setItem(row, col, item);
            } else if (item->text() != values.at(col)) {
                item->setText(values.at(col));
                item->setToolTip(item->text());
            }
        }
        m_table->item(row, 0)->setData(Qt::UserRole, QVariant::fromValue(peer.process));
        m_table->item(row, 0)->setToolTip(peer.process.path);
    }
    if (orderChanged) {
        const qsizetype selectedRow = keys.indexOf(selectedKey);
        if (selectedRow >= 0) {
            m_table->selectRow(int(selectedRow));
        } else if (currentRow >= 0) {
            m_table->clearSelection();
            m_table->setCurrentCell(-1, -1);
        }
        m_table->verticalScrollBar()->setValue(scrollPosition);
        m_visibleKeys = std::move(keys);
    }
}

} // namespace net
