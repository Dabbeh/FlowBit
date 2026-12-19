#pragma once

#include "processactions.h"
#include <QVector>

class QWidget;

namespace net {

void showProcessMenu(QWidget *parent, const QVector<ProcessIdentity> &processes,
                     const QString &appName, const QString &address = {},
                     const QString &executableName = {});

}
