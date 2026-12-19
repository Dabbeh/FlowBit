#include "processactions.h"

#include <QFileInfo>
#include <QCoreApplication>
#include <QHash>
#include <QSet>
#include <QStringList>
#include <map>
#include <mutex>
#include <vector>
#include <windows.h>
#include <tlhelp32.h>
#include <wct.h>

namespace net {
namespace {

struct CloseHandleDeleter {
    void operator()(void *handle) const { CloseHandle(handle); }
};
using Handle = std::unique_ptr<void, CloseHandleDeleter>;
using NativeProcessAction = LONG (NTAPI *)(HANDLE);

quint64 creationTime(HANDLE process)
{
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user))
        return 0;
    return (quint64(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}

QString windowsError(DWORD code = GetLastError())
{
    wchar_t *message = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, reinterpret_cast<wchar_t *>(&message), 0, nullptr);
    const QString text = message ? QString::fromWCharArray(message).trimmed()
                                 : QStringLiteral("Windows error %1").arg(code);
    LocalFree(message);
    return text;
}

Handle openVerified(const ProcessIdentity &process, DWORD access, QString *error)
{
    Handle handle(OpenProcess(access | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, process.pid));
    if (!handle) {
        *error = windowsError();
        return {};
    }
    if (!process.valid() || creationTime(handle.get()) != process.created
        || WaitForSingleObject(handle.get(), 0) != WAIT_TIMEOUT) {
        *error = QStringLiteral("This process has already exited. Select a current connection.");
        return {};
    }
    return handle;
}

bool controllable(HANDLE handle, DWORD pid)
{
    if (pid <= 4 || pid == GetCurrentProcessId())
        return false;
    using IsCritical = BOOL (WINAPI *)(HANDLE, PBOOL);
    static const auto isCritical = reinterpret_cast<IsCritical>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "IsProcessCritical"));
    BOOL critical = TRUE;
    return isCritical && isCritical(handle, &critical) && !critical;
}

Handle openControl(const ProcessIdentity &process, DWORD access, QString *error)
{
    auto handle = openVerified(process, access, error);
    if (handle && !controllable(handle.get(), process.pid)) {
        *error = QStringLiteral("Windows protects this process from these actions.");
        return {};
    }
    return handle;
}

NativeProcessAction nativeAction(const char *name)
{
    return reinterpret_cast<NativeProcessAction>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), name));
}

QString nativeError(LONG status)
{
    using ToWin32 = ULONG (WINAPI *)(LONG);
    const auto convert = reinterpret_cast<ToWin32>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError"));
    return convert ? windowsError(convert(status)) : QStringLiteral("Windows status %1").arg(quint32(status), 0, 16);
}

QString waitStatus(WCT_OBJECT_STATUS status)
{
    switch (status) {
    case WctStatusRunning: return QStringLiteral("running");
    case WctStatusBlocked: return QStringLiteral("blocked");
    case WctStatusOwned: return QStringLiteral("owned");
    case WctStatusNotOwned: return QStringLiteral("unowned");
    case WctStatusAbandoned: return QStringLiteral("abandoned");
    case WctStatusNoAccess: return QStringLiteral("access denied");
    default: return QStringLiteral("state unavailable");
    }
}

} // namespace

class ProcessActions::Impl {
public:
    struct Suspended {
        Handle handle;
        quint64 created;
    };
    std::map<quint32, Suspended> suspended;
    mutable std::mutex mutex;

    void resumeAll()
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto resume = nativeAction("NtResumeProcess");
        if (resume) {
            for (const auto &entry : suspended)
                resume(entry.second.handle.get());
        }
        suspended.clear();
    }
    ~Impl() { resumeAll(); }
};

ProcessActions::ProcessActions() : m_impl(std::make_unique<Impl>()) {}
ProcessActions::~ProcessActions() = default;

ProcessActions &ProcessActions::shared()
{
    static ProcessActions actions;
    static const auto connection = QObject::connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit,
        QCoreApplication::instance(), [] { actions.m_impl->resumeAll(); });
    Q_UNUSED(connection)
    return actions;
}

ProcessIdentity ProcessActions::identify(quint32 pid)
{
    Handle handle(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid));
    if (!handle || WaitForSingleObject(handle.get(), 0) != WAIT_TIMEOUT)
        return {};
    wchar_t path[32768];
    DWORD length = DWORD(std::size(path));
    if (!QueryFullProcessImageNameW(handle.get(), 0, path, &length))
        return {};
    return {pid, creationTime(handle.get()), QString::fromWCharArray(path, int(length))};
}

bool ProcessActions::canControl(const ProcessIdentity &process)
{
    QString error;
    return bool(openControl(process, 0, &error));
}

bool ProcessActions::isSuspended(const ProcessIdentity &process) const
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    const auto found = m_impl->suspended.find(process.pid);
    return found != m_impl->suspended.end() && found->second.created == process.created
        && WaitForSingleObject(found->second.handle.get(), 0) == WAIT_TIMEOUT;
}

QString ProcessActions::suspend(const ProcessIdentity &process)
{
    if (isSuspended(process))
        return {};
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    QString error;
    auto handle = openControl(process, PROCESS_SUSPEND_RESUME, &error);
    if (!handle)
        return error;
    const auto suspend = nativeAction("NtSuspendProcess");
    const auto resume = nativeAction("NtResumeProcess");
    if (!suspend || !resume)
        return QStringLiteral("Process suspension is unavailable on this Windows installation.");
    const LONG status = suspend(handle.get());
    if (status < 0) {
        resume(handle.get());
        return nativeError(status);
    }
    m_impl->suspended.insert_or_assign(process.pid, Impl::Suspended{std::move(handle), process.created});
    return {};
}

QString ProcessActions::resume(const ProcessIdentity &process)
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    const auto found = m_impl->suspended.find(process.pid);
    if (found == m_impl->suspended.end() || found->second.created != process.created)
        return QStringLiteral("This process was not suspended by Flowbit.");
    const auto resume = nativeAction("NtResumeProcess");
    if (!resume)
        return QStringLiteral("Process resumption is unavailable on this Windows installation.");
    const LONG status = resume(found->second.handle.get());
    if (status < 0)
        return nativeError(status);
    m_impl->suspended.erase(found);
    return {};
}

QString ProcessActions::end(const ProcessIdentity &process, bool tree)
{
    QString error;
    auto root = openControl(process, PROCESS_TERMINATE, &error);
    if (!root)
        return error;
    struct Target {
        ProcessIdentity process;
        Handle handle;
    };
    std::vector<Target> targets;
    targets.push_back({process, std::move(root)});
    if (tree) {
        FILETIME now{};
        GetSystemTimeAsFileTime(&now);
        const quint64 snapshotAt = (quint64(now.dwHighDateTime) << 32) | now.dwLowDateTime;
        Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
        if (snapshot.get() == INVALID_HANDLE_VALUE) {
            snapshot.release();
            return windowsError();
        }
        QMultiHash<quint32, quint32> children;
        PROCESSENTRY32W entry{};
        entry.dwSize = sizeof(entry);
        if (!Process32FirstW(snapshot.get(), &entry))
            return windowsError();
        do {
            if (entry.th32ProcessID != entry.th32ParentProcessID)
                children.insert(entry.th32ParentProcessID, entry.th32ProcessID);
        } while (Process32NextW(snapshot.get(), &entry));
        QSet<quint32> visited{process.pid};
        for (size_t index = 0; index < targets.size(); ++index) {
            const auto parent = targets[index].process;
            for (quint32 pid : children.values(parent.pid)) {
                if (visited.contains(pid))
                    continue;
                visited.insert(pid);
                const auto child = identify(pid);
                // Creation times reject a reused parent PID and any child PID
                // that has been recycled since the process snapshot was taken.
                if (!child.valid()) {
                    Handle alive(OpenProcess(SYNCHRONIZE, FALSE, pid));
                    if ((!alive && GetLastError() == ERROR_INVALID_PARAMETER)
                        || (alive && WaitForSingleObject(alive.get(), 0) == WAIT_OBJECT_0))
                        continue;
                    return QStringLiteral("Could not inspect child PID %1. The tree was left running.").arg(pid);
                }
                if (child.created < parent.created || child.created > snapshotAt)
                    continue;
                auto handle = openControl(child, PROCESS_TERMINATE, &error);
                if (!handle)
                    return QStringLiteral("Could not prepare child PID %1. %2").arg(pid).arg(error);
                targets.push_back({child, std::move(handle)});
            }
        }
    }
    QStringList failures;
    for (const auto &target : targets) {
        if (!TerminateProcess(target.handle.get(), 1)) {
            const DWORD code = GetLastError();
            if (WaitForSingleObject(target.handle.get(), 0) == WAIT_TIMEOUT)
                failures.append(QStringLiteral("PID %1 — %2").arg(target.process.pid).arg(windowsError(code)));
        }
    }
    return failures.join(QLatin1Char('\n'));
}

QString ProcessActions::analyzeWaitChain(const ProcessIdentity &process)
{
    QString error;
    const auto root = openVerified(process, 0, &error);
    if (!root)
        return error;
    Handle threads(CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0));
    if (threads.get() == INVALID_HANDLE_VALUE) {
        threads.release();
        return windowsError();
    }
    const HWCT session = OpenThreadWaitChainSession(0, nullptr);
    if (!session)
        return windowsError();
    struct CloseSession {
        HWCT handle;
        ~CloseSession() { CloseThreadWaitChainSession(handle); }
    } closeSession{session};
    QStringList report{QStringLiteral("%1 (PID %2)").arg(QFileInfo(process.path).fileName()).arg(process.pid)};
    THREADENTRY32 thread{};
    thread.dwSize = sizeof(thread);
    int analyzed = 0;
    if (!Thread32First(threads.get(), &thread))
        return windowsError();
    do {
        if (thread.th32OwnerProcessID != process.pid)
            continue;
        if (analyzed == 128) {
            report.append(QStringLiteral("Showing the first 128 threads."));
            break;
        }
        Handle current(OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, thread.th32ThreadID));
        if (!current || GetProcessIdOfThread(current.get()) != process.pid)
            continue;
        WAITCHAIN_NODE_INFO nodes[16]{};
        DWORD count = DWORD(std::size(nodes));
        BOOL cycle = FALSE;
        ++analyzed;
        // WCT_OUT_OF_PROC_FLAG follows a wait into another process.
        if (!GetThreadWaitChain(session, 0, 1, thread.th32ThreadID, &count, nodes, &cycle)) {
            report.append(QStringLiteral("Thread %1 — %2").arg(thread.th32ThreadID).arg(windowsError()));
            continue;
        }
        QStringList chain;
        for (DWORD i = 0; i < count && i < std::size(nodes); ++i) {
            const auto &node = nodes[i];
            if (node.ObjectType == WctThreadType) {
                chain.append(QStringLiteral("PID %1 / thread %2 (%3)").arg(node.ThreadObject.ProcessId)
                    .arg(node.ThreadObject.ThreadId).arg(waitStatus(node.ObjectStatus)));
            } else {
                const QString name = QString::fromWCharArray(node.LockObject.ObjectName,
                    int(wcsnlen(node.LockObject.ObjectName, WCT_OBJNAME_LENGTH)));
                chain.append(name.isEmpty() ? QStringLiteral("Wait object (%1)").arg(waitStatus(node.ObjectStatus)) : name);
            }
        }
        report.append(chain.join(QStringLiteral(" → ")));
        if (cycle)
            report.append(QStringLiteral("Deadlock detected in this chain."));
    } while (Thread32Next(threads.get(), &thread));
    if (!analyzed)
        report.append(QStringLiteral("No accessible threads remain in this process."));
    return report.join(QStringLiteral("\n\n"));
}

} // namespace net
