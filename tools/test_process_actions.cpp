// Process actions are exercised exclusively on children created by this test.
#include <QAction>
#include <QContextMenuEvent>
#include <QFile>
#include <QFontDatabase>
#include <QMenu>
#include <QMessageBox>
#include <QProcess>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <cstdio>
#include "appactivitypanel.h"
#include "../src/connectionspage.cpp"

using namespace net;

namespace {

template<class Predicate>
bool waitFor(Predicate ready, int timeout = 4000)
{
    QElapsedTimer elapsed;
    elapsed.start();
    while (!ready() && elapsed.elapsed() < timeout) {
        QApplication::processEvents();
        QThread::msleep(10);
    }
    return ready();
}

QString marker(const QString &directory, const QString &role)
{
    return directory + QLatin1Char('/') + role + QStringLiteral(".txt");
}

int fixture(const QStringList &args)
{
    const QString role = args[2];
    const QString directory = args[3];
    QFile heartbeat(marker(directory, role));
    if (!heartbeat.open(QIODevice::WriteOnly))
        return 2;
    heartbeat.write(QByteArray::number(QCoreApplication::applicationPid()) + '\n');
    heartbeat.flush();
    QProcess child;
    if (role == QStringLiteral("root") || role == QStringLiteral("branch")) {
        child.start(QCoreApplication::applicationFilePath(), {
            QStringLiteral("--fixture"),
            role == QStringLiteral("root") ? QStringLiteral("branch") : QStringLiteral("leaf"), directory});
        if (!child.waitForStarted())
            return 3;
    }
    for (;;) {
        heartbeat.write("tick\n");
        heartbeat.flush();
        QThread::msleep(20);
    }
}

ProcessIdentity fixtureIdentity(const QString &directory, const QString &role)
{
    QFile file(marker(directory, role));
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return ProcessActions::identify(file.readLine().trimmed().toUInt());
}

QAction *action(QMenu *menu, const QString &text)
{
    for (auto *item : menu->actions()) {
        if (item->text() == text)
            return item;
    }
    return nullptr;
}

} // namespace

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    if (app.arguments().size() == 4 && app.arguments()[1] == QStringLiteral("--fixture"))
        return fixture(app.arguments());
    QFontDatabase::addApplicationFont(QStringLiteral("C:/Windows/Fonts/segoeui.ttf"));
    theme::setMode(theme::Mode::Dark);
    theme::applyApplicationTheme();
    QTemporaryDir directory;
    if (!directory.isValid())
        return 2;
    int failures = 0;
    const auto check = [&](bool ok, const char *message) {
        std::printf("%s %s\n", ok ? "PASS" : "FAIL", message);
        failures += !ok;
    };
    QProcess root, unrelated;
    root.start(QCoreApplication::applicationFilePath(), {"--fixture", "root", directory.path()});
    unrelated.start(QCoreApplication::applicationFilePath(), {"--fixture", "unrelated", directory.path()});
    const bool started = root.waitForStarted() && unrelated.waitForStarted() && waitFor([&] {
        return fixtureIdentity(directory.path(), "root").valid()
            && fixtureIdentity(directory.path(), "branch").valid()
            && fixtureIdentity(directory.path(), "leaf").valid()
            && fixtureIdentity(directory.path(), "unrelated").valid();
    });
    check(started, "the test owns a root, child, grandchild, and unrelated process");
    ProcessActions controls;
    const auto parent = fixtureIdentity(directory.path(), "root");
    const auto branch = fixtureIdentity(directory.path(), "branch");
    const auto leaf = fixtureIdentity(directory.path(), "leaf");
    const auto other = fixtureIdentity(directory.path(), "unrelated");
    if (!started) {
        for (const QString &role : {"root", "branch", "leaf", "unrelated"})
            controls.end(fixtureIdentity(directory.path(), role), true);
        return 2;
    }
    check(ProcessActions::canControl(other), "the running fixture exposes process actions");
    auto stale = other;
    ++stale.created;
    check(!ProcessActions::canControl(stale) && !controls.end(stale, false).isEmpty()
              && ProcessActions::identify(other.pid).valid(),
          "a stale creation time cannot terminate a different process with that PID");
    const auto self = ProcessActions::identify(quint32(QCoreApplication::applicationPid()));
    check(!ProcessActions::canControl(self) && !controls.end(self, false).isEmpty(),
          "Flowbit protects its own process");
    check(!ProcessActions::canControl({}), "an unidentified connection has no destructive actions");

    const QString heartbeat = marker(directory.path(), "unrelated");
    check(controls.suspend(other).isEmpty() && controls.isSuspended(other),
          "suspending a fixture records the selected process");
    QThread::msleep(80);
    const auto pausedSize = QFileInfo(heartbeat).size();
    QThread::msleep(120);
    check(QFileInfo(heartbeat).size() == pausedSize, "suspension stops the fixture's heartbeat");
    check(controls.suspend(other).isEmpty() && controls.resume(other).isEmpty()
              && !controls.isSuspended(other)
              && waitFor([&] { return QFileInfo(heartbeat).size() > pausedSize; }),
          "suspending twice and resuming once restores execution");
    {
        ProcessActions temporary;
        check(temporary.suspend(other).isEmpty(), "a temporary controller can suspend its fixture");
    }
    const auto resumedSize = QFileInfo(heartbeat).size();
    check(waitFor([&] { return QFileInfo(heartbeat).size() > resumedSize; }),
          "closing Flowbit's controller resumes processes it suspended");
    const QString waits = ProcessActions::analyzeWaitChain(other);
    check(waits.contains(QStringLiteral("PID %1").arg(other.pid)) && waits.contains(QStringLiteral("thread")),
          "Windows wait chain analysis reports the selected fixture's threads");

    {
        ConnectionsPage page;
        app.processEvents();
        page.m_capture->stop();
        page.m_capture->error.store(0);
        auto &peers = page.m_capture->latest.peers;
        peers.insert("selected", {QFileInfo(other.path).fileName(), "Fixture", "203.0.113.7",
            443, false, {10, 20}, 0, other});
        page.resize(1000, 600);
        page.show();
        app.processEvents();
        page.renderRows();
        check(page.m_table->columnCount() == 7
                  && page.m_table->item(0, 6)->text() == QString::number(other.pid),
              "the connection row displays its exact PID");
        bool menuOpened = false;
        bool menuActions = false;
        QTimer::singleShot(0, &page, [&] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            menuOpened = menu != nullptr;
            if (!menu)
                return;
            auto *end = action(menu, "End Process");
            auto *tree = action(menu, "End Process Tree");
            auto *suspend = action(menu, "Suspend Process");
            auto *resume = action(menu, "Resume Process");
            auto *search = action(menu, "Search Online");
            auto *wait = action(menu, QStringLiteral("Analyze Wait Chain…"));
            auto *copy = action(menu, "Copy IP");
            menuActions = end && tree && suspend && resume && search && wait && copy
                && end->isEnabled() && tree->isEnabled() && suspend->isEnabled()
                && !resume->isEnabled() && wait->isEnabled() && search->isEnabled();
            if (copy)
                QTest::mouseClick(menu, Qt::LeftButton, Qt::NoModifier, menu->actionGeometry(copy).center());
            else
                menu->close();
        });
        QTest::mouseClick(page.m_table->viewport(), Qt::LeftButton, Qt::NoModifier,
            page.m_table->visualItemRect(page.m_table->item(0, 0)).center());
        check(menuOpened && menuActions, "a left click opens the requested process menu with correct enabled states");
        check(QApplication::clipboard()->text() == QStringLiteral("203.0.113.7"),
              "Copy IP uses the clicked connection");

        bool asked = false;
        QTimer::singleShot(0, &page, [&] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            auto *end = menu ? action(menu, "End Process") : nullptr;
            if (!end) {
                if (menu)
                    menu->close();
                return;
            }
            QTimer::singleShot(0, &page, [&] {
                if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                    asked = box->text().contains(QString::number(other.pid));
                    box->button(QMessageBox::No)->click();
                }
            });
            QTest::mouseClick(menu, Qt::LeftButton, Qt::NoModifier, menu->actionGeometry(end).center());
        });
        QTest::mouseClick(page.m_table->viewport(), Qt::LeftButton, Qt::NoModifier,
            page.m_table->visualItemRect(page.m_table->item(0, 0)).center());
        check(asked && ProcessActions::identify(other.pid).valid(),
              "End Process asks about the selected PID and cancelling leaves it running");

        bool suspendedFromMenu = false;
        QTimer::singleShot(0, &page, [&] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            auto *pause = menu ? action(menu, "Suspend Process") : nullptr;
            if (!pause) {
                if (menu)
                    menu->close();
                return;
            }
            QTimer::singleShot(0, &page, [&] {
                if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                    suspendedFromMenu = box->text().contains(QString::number(other.pid));
                    box->button(QMessageBox::Yes)->click();
                }
            });
            QTest::mouseClick(menu, Qt::LeftButton, Qt::NoModifier, menu->actionGeometry(pause).center());
        });
        QTest::mouseClick(page.m_table->viewport(), Qt::LeftButton, Qt::NoModifier,
            page.m_table->visualItemRect(page.m_table->item(0, 0)).center());
        check(suspendedFromMenu && ProcessActions::shared().isSuspended(other),
              "suspending through Connections records a shared suspension");
        ConnectionsPage::Capture::updatePeers(peers, {}, kRecentMs + 1000);
        page.renderRows();
        check(page.m_table->rowCount() == 1, "a suspended connection survives the normal inactivity timeout");
        bool resumeEnabled = false;
        QTimer::singleShot(0, &page, [&] {
            if (auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget())) {
                auto *resume = action(menu, "Resume Process");
                auto *pause = action(menu, "Suspend Process");
                resumeEnabled = resume && pause && resume->isEnabled() && !pause->isEnabled();
                menu->setActiveAction(nullptr);
                menu->grab().save(QStringLiteral("build/tests/process-actions/paused-menu.png"));
                menu->close();
            }
        });
        QTest::mouseClick(page.m_table->viewport(), Qt::LeftButton, Qt::NoModifier,
            page.m_table->visualItemRect(page.m_table->item(0, 0)).center());
        check(resumeEnabled, "the paused process offers Resume and disables Suspend");

        AppMonitor monitor;
        AppActivityPanel activity(nullptr);
        activity.setAnimated(false);
        activity.resize(1000, 500);
        activity.show();
        activity.setExpanded(true);
        activity.m_monitor = &monitor;
        monitor.forceRunningForTesting();
        monitor.injectForTesting(other.pid, other.path, 100, 0);
        monitor.flushForTesting(1);
        activity.refresh();
        monitor.flushForTesting(1);
        for (int refresh = 0; refresh < 8; ++refresh)
            activity.refresh();
        check(activity.m_ranked.size() == 1 && activity.m_ranked[0].pids.contains(other.pid),
              "idle dashboard refreshes retain the suspended app and its resumable PID");
        activity.rebuildTable();
        activity.layoutContent();
        activity.setAnimHeight(activity.contentHeight());
        app.processEvents();
        bool dashboardResume = false;
        QTimer::singleShot(0, &activity, [&] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            auto *resume = menu ? action(menu, "Resume Process") : nullptr;
            dashboardResume = resume && resume->isEnabled();
            if (dashboardResume)
                QTest::mouseClick(menu, Qt::LeftButton, Qt::NoModifier, menu->actionGeometry(resume).center());
            else if (menu)
                menu->close();
        });
        const auto point = activity.m_table->visualItemRect(activity.m_table->item(0, 0)).center();
        QContextMenuEvent context(QContextMenuEvent::Mouse, point, activity.m_table->viewport()->mapToGlobal(point));
        QApplication::sendEvent(activity.m_table->viewport(), &context);
        const auto afterResume = QFileInfo(heartbeat).size();
        check(dashboardResume && !ProcessActions::shared().isSuspended(other)
                  && waitFor([&] { return QFileInfo(heartbeat).size() > afterResume; }),
              "right-clicking Show More resumes a process suspended in Connections");
        monitor.injectForTesting(other.pid, other.path, 100, 0);
        monitor.flushForTesting(1);
        activity.refresh();
        monitor.flushForTesting(1);
        for (int i = 0; i < 4; ++i)
            activity.refresh();
        bool unavailableResume = false;
        QTimer::singleShot(0, &activity, [&] {
            if (auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget())) {
                auto *resume = action(menu, "Resume Process");
                auto *pause = action(menu, "Suspend Process");
                auto *search = action(menu, "Search Online");
                unavailableResume = resume && pause && !resume->isEnabled() && pause->isEnabled()
                    && search && search->isEnabled();
                menu->setActiveAction(nullptr);
                menu->grab().save(QStringLiteral("build/tests/process-actions/running-menu.png"));
                menu->close();
            }
        });
        QApplication::sendEvent(activity.m_table->viewport(), &context);
        check(unavailableResume, "idle running app retains Suspend and Search with Resume disabled");
        activity.refresh();
        check(activity.m_ranked.isEmpty(), "ordinary idle rows expire after four refreshes");

        monitor.injectForTesting(other.pid, other.path, 100, 0);
        monitor.injectForTesting(parent.pid, parent.path, 100, 0);
        monitor.flushForTesting(1);
        activity.refresh();
        bool pidMenu = false;
        QTimer::singleShot(0, &activity, [&] {
            if (auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget())) {
                pidMenu = menu->actions().size() == 3
                    && menu->actions()[1]->menu() && menu->actions()[2]->menu()
                    && QSet<QString>{menu->actions()[1]->text(), menu->actions()[2]->text()}
                        == QSet<QString>{QStringLiteral("PID %1").arg(other.pid),
                                         QStringLiteral("PID %1").arg(parent.pid)};
                menu->close();
            }
        });
        QApplication::sendEvent(activity.m_table->viewport(), &context);
        check(pidMenu, "a grouped application offers a separate menu for each verified PID");
        monitor.injectForTesting(other.pid, QStringLiteral("C:/missing/example.exe"), 100, 0);
        monitor.flushForTesting(1);
        activity.refresh();
        bool searchOnly = false;
        QTimer::singleShot(0, &activity, [&] {
            if (auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget())) {
                auto *search = action(menu, "Search Online");
                searchOnly = search && search->isEnabled() && !action(menu, "End Process");
                menu->close();
            }
        });
        QApplication::sendEvent(activity.m_table->viewport(), &context);
        check(searchOnly, "an executable mismatch offers search without process control");
    }

    check(controls.end(branch, false).isEmpty() && waitFor([&] { return !ProcessActions::identify(branch.pid).valid(); })
              && ProcessActions::identify(parent.pid).valid() && ProcessActions::identify(leaf.pid).valid(),
          "End Process ends only that fixture and preserves its parent and child");
    // Finish the now-orphaned leaf explicitly, then create another tree for the tree test.
    controls.end(leaf, false);
    controls.end(parent, false);
    waitFor([&] { return !ProcessActions::identify(leaf.pid).valid(); });
    root.waitForFinished();
    QFile::remove(marker(directory.path(), "root"));
    QFile::remove(marker(directory.path(), "branch"));
    QFile::remove(marker(directory.path(), "leaf"));
    root.start(QCoreApplication::applicationFilePath(), {"--fixture", "root", directory.path()});
    const bool treeStarted = root.waitForStarted() && waitFor([&] {
        return fixtureIdentity(directory.path(), "leaf").valid();
    });
    check(treeStarted, "a fresh disposable tree is available");
    const auto root2 = fixtureIdentity(directory.path(), "root");
    const auto branch2 = fixtureIdentity(directory.path(), "branch");
    const auto leaf2 = fixtureIdentity(directory.path(), "leaf");
    check(treeStarted && controls.end(root2, true).isEmpty() && waitFor([&] {
        return !ProcessActions::identify(root2.pid).valid()
            && !ProcessActions::identify(branch2.pid).valid()
            && !ProcessActions::identify(leaf2.pid).valid();
    }) && ProcessActions::identify(other.pid).valid(),
          "End Process Tree ends descendants and preserves an unrelated process with the same executable");
    // Cleanup is restricted to identities captured from our own fixture files.
    for (const auto &process : {root2, branch2, leaf2, other})
        controls.end(process, false);
    root.waitForFinished();
    unrelated.waitForFinished();
    std::printf("%d failures\n", failures);
    return failures ? 1 : 0;
}
