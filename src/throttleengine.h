#pragma once

#include "settings.h"

#include <QObject>
#include <QString>

#include <atomic>
#include <mutex>
#include <chrono>
#include <thread>

namespace net {

// Token bucket that turns "bytes per second" into "how long must this packet
// wait". Tokens refill continuously from a steady clock, so a rate change or a
// stop request is picked up within one sleep slice.
//
// Exposed in the header (rather than hidden in the .cpp) so the pacing maths can
// be unit-tested without touching the network - see tools/test_pacer.cpp.
class Pacer
{
public:
    static constexpr qint64 kMinBurstBytes = 64 * 1024;
    static constexpr int kSleepSliceMs = 5;
    static constexpr int kMaxSleepSliceMs = 25;

    explicit Pacer(qint64 rateBps) { setRate(rateBps); }

    void setRate(qint64 rateBps)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (rateBps == m_rate)
            return;
        m_rate = rateBps;
        m_burst = std::max<qint64>(kMinBurstBytes, m_rate / 4);
        m_tokens = std::min(m_tokens, m_burst);
        if (m_tokens < 0)
            m_tokens = 0;
    }

    qint64 rate() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_rate;
    }

    // Reserve credit without blocking a shared packet sender. The caller can
    // service another application and retry after the reported delay.
    bool tryConsume(size_t packetLen, qint64 *waitMs)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        *waitMs = 0;
        if (m_rate <= 0)
            return true;
        refillLocked();
        const qint64 bytes = static_cast<qint64>(packetLen);
        if (bytes <= m_tokens) {
            m_tokens -= bytes;
            return true;
        }
        *waitMs = std::max<qint64>(1, ((bytes - m_tokens) * 1000) / m_rate);
        return false;
    }

    // Blocks until the packet may be released. Returns false if `stopFlag` was
    // raised while waiting (the caller should still forward the packet).
    bool waitFor(size_t packetLen, const std::atomic<bool> &stopFlag,
                 qint64 *currentRate = nullptr)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_rate <= 0) {
                if (currentRate)
                    *currentRate = m_rate;
                return true;
            }

            if (m_last.time_since_epoch().count() == 0)
                m_last = Clock::now();

            refillLocked();

            if (static_cast<qint64>(packetLen) <= m_tokens) {
                m_tokens -= static_cast<qint64>(packetLen);
                if (currentRate)
                    *currentRate = m_rate;
                return true;
            }
        }

        // Not enough credit: wait only as long as the current deficit requires.
        // The loop re-checks the live rate every slice so a change takes effect
        // immediately instead of after the whole (possibly seconds-long) wait.
        qint64 waitMs = kSleepSliceMs;
        for (;;) {
            if (stopFlag.load(std::memory_order_relaxed))
                break;

            {
                std::lock_guard<std::mutex> lock(m_mutex);

                if (m_rate <= 0) {
                    // Became unlimited mid-wait: release immediately.
                    if (currentRate)
                        *currentRate = 0;
                    return true;
                }
                if (static_cast<qint64>(packetLen) <= m_tokens)
                    break;

                const qint64 deficit = static_cast<qint64>(packetLen) - m_tokens;
                waitMs = (deficit * 1000) / m_rate;
                if (waitMs < kSleepSliceMs)
                    waitMs = kSleepSliceMs;
                waitMs = std::min<qint64>(waitMs, kMaxSleepSliceMs);
            }

            // Slept without the lock: a rate change must not have to wait for a pacing slice.
            std::this_thread::sleep_for(std::chrono::milliseconds(waitMs));

            std::lock_guard<std::mutex> lock(m_mutex);
            refillLocked();
        }

        std::lock_guard<std::mutex> lock(m_mutex);
        if (static_cast<qint64>(packetLen) <= m_tokens)
            m_tokens -= static_cast<qint64>(packetLen);
        else
            m_tokens = 0;  // stop requested: let the packet through anyway

        if (currentRate)
            *currentRate = m_rate;
        return !stopFlag.load(std::memory_order_relaxed);
    }

private:
    using Clock = std::chrono::steady_clock;

    // Callers hold m_mutex.
    void refillLocked()
    {
        const auto now = Clock::now();
        if (m_rate > 0 && m_last.time_since_epoch().count() != 0) {
            const auto elapsedUs =
                std::chrono::duration_cast<std::chrono::microseconds>(now - m_last).count();
            const double credit = m_fractionalTokens + double(m_rate) * elapsedUs / 1000000.0;
            const qint64 whole = static_cast<qint64>(std::min(credit, double(m_burst)));
            m_tokens = std::min(m_burst, m_tokens + whole);
            m_fractionalTokens = m_tokens == m_burst ? 0.0 : credit - whole;
        }
        m_last = now;
    }

    // Guarded, because the rate is changed from the GUI thread while a packet worker sits in
    // waitFor(). These were plain qint64: setRate() wrote m_rate/m_burst/m_tokens while the worker
    // read and updated the same fields, which is a data race - undefined behaviour, not merely an
    // occasional stale read. The mutex is never held across the sleep below, so pacing is not
    // serialised with the rate change, only with its own bookkeeping.
    mutable std::mutex m_mutex;
    qint64 m_rate = 0;
    qint64 m_burst = kMinBurstBytes;
    qint64 m_tokens = 0;
    double m_fractionalTokens = 0.0;
    Clock::time_point m_last{};
};

// System-wide bandwidth limiter built on WinDivert.
//
// One worker thread per direction ("inbound" / "outbound") diverts matching
// packets to user mode and re-injects them through a token bucket, so the
// sender's TCP stack self-clocks down to the configured rate.
//
// A direction with a 0 (unlimited) rate keeps its WinDivert handle *closed*:
// while unlimited the engine is entirely out of the packet path, adding no
// latency and no CPU cost. Switching a direction back to unlimited closes the
// handle, and WinDivert automatically re-injects anything still queued.
//
// All public methods must be called from the thread that owns the engine
// (normally the GUI thread); workers are plain std::thread and report back
// through queued signals.
class ThrottleEngine : public QObject
{
    Q_OBJECT

public:
    explicit ThrottleEngine(QObject *parent = nullptr);
    ~ThrottleEngine() override;

    // Applies new per-direction rates in BYTES PER SECOND (0 = uncapped).
    // Starts, stops, or leaves each direction's worker running as needed.
    //
    // Bytes/sec is the app-wide canonical unit (see settings.h), so no
    // conversion happens here and a caller cannot accidentally pass KB/s.
    // What the driver service looked like when startup checked it.
    enum class DriverReadiness {
        Ready,          // usable now, or startable on demand
        Repaired,       // it had been left disabled, and the start type was restored
        Held,           // another instance is holding it; it will be fine once that exits
        NeedsRestart,   // an unusable service could not be recovered
        Unavailable,    // no service, or one belonging to a different application
    };

    // Called once at startup, before the first apply.
    //
    // First probes the loaded driver without installing or intercepting traffic.
    // WinDivert's normal temporary service may read DISABLED/pending deletion;
    // a successful probe prevents that state from triggering a needless repair.
    // Only an unavailable driver goes through registration or service recovery.
    //
    // Static, because it is a property of the installation rather than of an engine instance -
    // it touches no member state. That is what lets the application-limiter, which owns its own
    // driver handles, call it before deciding a limit cannot be enforced.
    static DriverReadiness ensureDriverReady();

    // Makes WinDivert register its own driver service, and reports whether it worked.
    //
    // The service is created by WinDivertOpen, the first time the driver is opened - measured,
    // not assumed. Flowbit only opens the driver when a limit is set, so on a fresh install
    // nothing ever registers it and every limit fails until the user happens to know to run the
    // application elevated from a folder holding both driver files.
    //
    // Opening with a filter that matches nothing makes the library register itself without
    // intercepting a single packet. The handle is closed immediately.
    //
    // Static, because it has nothing to do with an instance: it is a property of the
    // installation, and the installer calls it through a command-line switch with no engine
    // running at all.
    //
    // Needs administrator rights. Returns false without them, which is the honest answer rather
    // than a failure the caller has to interpret.
    static bool registerDriverService();

    void apply(RateBps downBps, RateBps upBps);

    // Detaches from the network entirely (all directions uncapped).
    void detach();

    bool isThrottling() const;
    RateBps downBps() const { return m_downBps.load(); }
    RateBps upBps() const { return m_upBps.load(); }

    // Cumulative counters, useful for a sanity check that packets really flow.
    quint64 downPackets() const { return m_downPackets.load(); }
    quint64 upPackets() const { return m_upPackets.load(); }

signals:
    void errorOccurred(const QString &message);
    void stateChanged(bool throttling);

private:
    struct Direction {
        const char *filter = nullptr;
        const char *label = nullptr;

        std::thread worker;
        std::atomic<bool> stopRequested{false};
        std::atomic<bool> finished{false};    // worker returned; handle is gone
        std::atomic<qint64> rateBps{0};       // 0 = unlimited
        std::atomic<quint64> packets{0};
        std::atomic<quint64> bytes{0};
        std::atomic<void *> handle{nullptr};  // HANDLE, owned by the worker

        bool running() const { return worker.joinable(); }
    };

    void reconfigure(Direction &dir);
    void startWorker(Direction &dir);
    void stopWorker(Direction &dir);
    // Returns the worker's published WinDivert handle, or nullptr if it never
    // appeared (still starting up, or the driver open failed).
    void *waitForHandle(Direction &dir);
    void workerMain(Direction &dir);

    Direction m_in;
    Direction m_out;
    std::atomic<RateBps> m_downBps{0};
    std::atomic<RateBps> m_upBps{0};
    std::atomic<bool> m_throttling{false};
    std::atomic<quint64> m_downPackets{0};
    std::atomic<quint64> m_upPackets{0};
};

} // namespace net
