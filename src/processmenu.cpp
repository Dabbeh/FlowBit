#include "processmenu.h"

#include <QApplication>
#include <QClipboard>
#include <QCursor>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileInfo>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QThread>
#include <QUrl>
#include <QUrlQuery>
#include <QVBoxLayout>

namespace net {
namespace {

enum class Action { End, Tree, Analyze, Suspend, Resume, Search, Copy };
struct Choice {
    Action action;
    ProcessIdentity process;
};

void addActions(QMenu *menu, QHash<QAction *, Choice> &choices, const ProcessIdentity &process,
                const QString &address)
{
    auto &controls = ProcessActions::shared();
    const bool canControl = ProcessActions::canControl(process);
    const bool suspended = controls.isSuspended(process);
    const auto add = [&](const QString &title, Action operation, bool enabled) {
        auto *action = menu->addAction(title);
        action->setEnabled(enabled);
        choices.insert(action, {operation, process});
    };
    add(QStringLiteral("End Process"), Action::End, canControl);
    add(QStringLiteral("End Process Tree"), Action::Tree, canControl);
    menu->addSeparator();
    add(QStringLiteral("Analyze Wait Chain…"), Action::Analyze, process.valid());
    menu->addSeparator();
    add(QStringLiteral("Suspend Process"), Action::Suspend, canControl && !suspended);
    // Resuming uses the handle retained at suspension, even if the process
    // subsequently changes the permissions required to open a new handle.
    add(QStringLiteral("Resume Process"), Action::Resume, suspended);
    menu->addSeparator();
    add(QStringLiteral("Search Online"), Action::Search, !process.path.isEmpty());
    if (!address.isEmpty())
        add(QStringLiteral("Copy IP"), Action::Copy, true);
}

} // namespace

void showProcessMenu(QWidget *parent, const QVector<ProcessIdentity> &processes,
                     const QString &appName, const QString &address, const QString &executableName)
{
    QMenu menu(parent);
    menu.setObjectName(QStringLiteral("processMenu"));
    QHash<QAction *, Choice> choices;
    if (processes.isEmpty() && !executableName.isEmpty()) {
        menu.addAction(QStringLiteral("Process unavailable"))->setEnabled(false);
        ProcessIdentity searchOnly;
        searchOnly.path = executableName;
        choices.insert(menu.addAction(QStringLiteral("Search Online")), {Action::Search, searchOnly});
    } else if (processes.size() > 1) {
        menu.addSection(appName);
        for (const auto &process : processes) {
            auto *sub = menu.addMenu(QStringLiteral("PID %1").arg(process.pid));
            addActions(sub, choices, process, address);
        }
    } else {
        const auto process = processes.value(0);
        menu.addSection(process.pid ? QStringLiteral("%1 (PID %2)").arg(appName).arg(process.pid) : appName);
        addActions(&menu, choices, process, address);
    }
    auto *selected = menu.exec(QCursor::pos());
    const auto found = choices.constFind(selected);
    if (found == choices.cend())
        return;
    // The row can change during a live refresh. Retain the identity associated
    // with the clicked action through all confirmation event loops.
    const Choice choice = found.value();
    const ProcessIdentity process = choice.process;
    const QString name = QFileInfo(process.path).fileName();
    const QString label = QStringLiteral("%1 (PID %2)").arg(name.isEmpty() ? appName : name).arg(process.pid);
    auto &controls = ProcessActions::shared();
    switch (choice.action) {
    case Action::Copy:
        QApplication::clipboard()->setText(address);
        return;
    case Action::Search: {
        QUrl url(QStringLiteral("https://www.bing.com/search"));
        QUrlQuery query;
        query.addQueryItem(QStringLiteral("q"), name);
        url.setQuery(query);
        QDesktopServices::openUrl(url);
        return;
    }
    case Action::Analyze: {
        auto *dialog = new QDialog(parent);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->setWindowTitle(QStringLiteral("Wait Chain — %1").arg(label));
        auto *layout = new QVBoxLayout(dialog);
        auto *report = new QPlainTextEdit(QStringLiteral("Analyzing Windows thread waits…"), dialog);
        report->setReadOnly(true);
        layout->addWidget(report);
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, dialog);
        QObject::connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::close);
        layout->addWidget(buttons);
        dialog->resize(680, 420);
        auto result = std::make_shared<QString>();
        auto *worker = QThread::create([process, result] { *result = ProcessActions::analyzeWaitChain(process); });
        QObject::connect(worker, &QThread::finished, report, [report, result] { report->setPlainText(*result); });
        QObject::connect(worker, &QThread::finished, worker, &QObject::deleteLater);
        dialog->show();
        worker->start();
        return;
    }
    case Action::Resume: {
        const QString error = controls.resume(process);
        if (!error.isEmpty())
            QMessageBox::warning(parent, QStringLiteral("Process action"), error);
        return;
    }
    default:
        break;
    }
    const bool pause = choice.action == Action::Suspend;
    const bool tree = choice.action == Action::Tree;
    const QString title = pause ? QStringLiteral("Suspend Process")
        : tree ? QStringLiteral("End Process Tree") : QStringLiteral("End Process");
    const QString message = pause
        ? QStringLiteral("Pause %1?\n\nIts windows and network activity will stop responding until it resumes. "
                         "Flowbit will resume it when Flowbit exits.").arg(label)
        : tree ? QStringLiteral("End %1 and its current child processes?\n\nUnsaved work in those processes may be lost.").arg(label)
               : QStringLiteral("End %1?\n\nUnsaved work in this process may be lost.").arg(label);
    if (QMessageBox::question(parent, title, message, QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        != QMessageBox::Yes)
        return;
    const QString error = pause ? controls.suspend(process) : controls.end(process, tree);
    if (!error.isEmpty())
        QMessageBox::warning(parent, QStringLiteral("Process action"), error);
}

} // namespace net
