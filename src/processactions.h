#pragma once

#include <QMetaType>
#include <QString>
#include <memory>

namespace net {

struct ProcessIdentity {
    quint32 pid = 0;
    quint64 created = 0;
    QString path;

    bool valid() const { return pid != 0 && created != 0 && !path.isEmpty(); }
};

class ProcessActions {
public:
    ProcessActions();
    ~ProcessActions();
    static ProcessActions &shared();
    static ProcessIdentity identify(quint32 pid);
    static bool canControl(const ProcessIdentity &process);
    bool isSuspended(const ProcessIdentity &process) const;
    QString end(const ProcessIdentity &process, bool tree);
    QString suspend(const ProcessIdentity &process);
    QString resume(const ProcessIdentity &process);
    static QString analyzeWaitChain(const ProcessIdentity &process);

private:
    class Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace net

Q_DECLARE_METATYPE(net::ProcessIdentity)
