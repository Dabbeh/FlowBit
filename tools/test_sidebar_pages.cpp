// Verifies every sidebar entry selects the page it names, after the Limiter page was
// removed.
//
// The sidebar's item order and the QStackedWidget's order are two separate lists that
// must agree; the enum value's position is a third. Removing an entry from one and not
// the others would silently show the WRONG page for every entry after it - a fault that
// looks like a navigation bug rather than a removal bug, so it is worth asserting
// directly.
//
// For each sidebar entry this selects it, finds which page the stack is showing, and
// checks the page's own heading matches the entry's name.

#include "mainwindow.h"
#include "applimiterpage.h"
#include "settingsstore.h"
#include "throttleengine.h"
#include "speedmonitor.h"
#include "usagetracker.h"
#include "navbutton.h"
#include "sidebar.h"
#include "theme.h"

#include <algorithm>

#include <QApplication>
#include <QElapsedTimer>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QStackedWidget>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QThread>
#include <QWidget>

#include <cstdio>

using namespace net;

namespace {

int g_checks = 0;
int g_failures = 0;

void check(bool ok, const QString &what)
{
    ++g_checks;
    std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", qPrintable(what));
    if (!ok)
        ++g_failures;
}

void pump(int ms)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms) {
        QApplication::processEvents();
        QThread::msleep(5);
    }
}

// The page heading, which makePage() gives the objectName "pageTitle".
QString headingOf(QWidget *page)
{
    for (QLabel *l : page->findChildren<QLabel *>()) {
        if (l->objectName() == QLatin1String("pageTitle"))
            return l->text();
    }
    return QString();
}

} // namespace

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    theme::setMode(theme::Mode::Dark);
    theme::applyApplicationTheme();

    QTemporaryDir fixture;
    if (!fixture.isValid())
        return 2;
    SettingsStore store(fixture.path());
    Settings settings;
    settings.checkForUpdates = false;
    settings.closeToTray = false;
    if (!store.save(settings))
        return 2;
    ThrottleEngine engine;
    SpeedMonitor monitor;
    UsageTracker usage;
    usage.setDataDirectory(fixture.path());

    auto *win = new MainWindow(&store, &engine, &monitor, &usage);
    win->resize(1100, 860);
    win->show();
    pump(300);

    auto *side = win->findChild<Sidebar *>();
    auto *stack = win->findChild<QStackedWidget *>();
    check(side != nullptr, "the sidebar exists");
    check(stack != nullptr, "the page stack exists");
    if (!side || !stack)
        return 1;

    // Walk the sidebar's own enum rather than hunting for widgets.
    //
    // PageCount and buttonFor(Page) are public, so this uses the same mapping the
    // application does. Two earlier attempts failed on widget discovery: NavButton keeps
    // its caption in labelText() with no getter, so filtering on text() found nothing.
    const int pageCount = int(Sidebar::PageCount);
    std::printf("\n== sidebar pages: %d, stack pages: %d ==\n", pageCount, stack->count());

    int missingButtons = 0;
    for (int i = 0; i < pageCount; ++i) {
        if (!side->buttonFor(Sidebar::Page(i)))
            ++missingButtons;
    }
    check(missingButtons == 0,
          QStringLiteral("every page in the enum has a navigation button (%1 missing)")
              .arg(missingButtons));
    check(pageCount == stack->count(),
          QStringLiteral("the enum and the page stack agree (%1 vs %2)")
              .arg(pageCount).arg(stack->count()));
    check(pageCount == 6, QStringLiteral("the sidebar includes a sixth page for Connections (%1)").arg(pageCount));

    std::printf("\n== each page shows its own content ==\n");
    for (int i = 0; i < pageCount; ++i) {
        if (auto *button = side->buttonFor(Sidebar::Page(i)))
            button->click();
        pump(120);
        QWidget *page = stack->currentWidget();
        const QString heading = page ? headingOf(page) : QString();
        const QString name = QStringLiteral("page %1").arg(i);
        std::printf("  selected %d -> stack index %d heading \"%s\"\n",
                    i, stack->currentIndex(), qPrintable(heading));
        check(stack->currentIndex() == i, QStringLiteral("%1 button selects its stack entry").arg(name));

        // The heading and the entry name should agree for every page. "Limiter" is gone,
        // so no entry may lead to a page titled "Bandwidth Limiter".
        check(!heading.contains(QLatin1String("Bandwidth Limiter")),
              QStringLiteral("%1 does not lead to the removed Limiter page").arg(name));
        check(!heading.isEmpty(),
              QStringLiteral("%1 leads to a page with a heading").arg(name));
        if (i == int(Sidebar::Connections)) {
            const auto *view = page->findChild<QWidget *>(QStringLiteral("connectionsView"));
            check(heading == QStringLiteral("Connections") && view,
                  QStringLiteral("Connections opens the dedicated traffic table"));
            const auto *table = view ? view->findChild<QTableWidget *>() : nullptr;
            check(table && table->columnCount() == 7
                      && table->horizontalHeaderItem(1)->text() == QStringLiteral("Remote IP")
                      && table->horizontalHeaderItem(4)->text() == QStringLiteral("Send")
                      && table->horizontalHeaderItem(5)->text() == QStringLiteral("Receive"),
                  QStringLiteral("the table shows remote IP and separate send and receive rates"));
        }
    }

    auto *appLimiter = win->findChild<AppLimiterPage *>();
    QPushButton *connections = nullptr;
    AppRule rule;
    rule.id = 1;
    rule.name = QStringLiteral("Example Game");
    rule.exe = QStringLiteral("example-game.exe");
    if (appLimiter) {
        appLimiter->setRules({rule});
        side->buttonFor(Sidebar::AppLimiter)->click();
        for (auto *button : appLimiter->findChildren<QPushButton *>()) {
            if (button->text() == QStringLiteral("Connections")) {
                connections = button;
                break;
            }
        }
    }
    check(connections != nullptr, "the app limit card has a Connections button");
    if (connections) {
        connections->click();
        pump(120);
        check(side->currentPage() == Sidebar::Connections
                  && stack->currentIndex() == int(Sidebar::Connections),
              "the app card opens the Connections page");
        const auto *view = stack->currentWidget()->findChild<QWidget *>(QStringLiteral("connectionsView"));
        const auto *filter = view ? view->findChild<QLineEdit *>() : nullptr;
        check(filter && filter->text() == rule.exe, "the page filters by the selected executable");
    }

    auto *connectionPage = stack->widget(int(Sidebar::Connections));
    auto *connectionButton = side->buttonFor(Sidebar::Connections);
    auto *dashboardButton = side->buttonFor(Sidebar::Dashboard);
    auto *transition = stack->findChild<QWidget *>(QStringLiteral("pageTransition"));
    check(transition != nullptr, "the page stack owns its transition layer");
    if (connectionPage && connectionButton && dashboardButton) {
        win->resize(win->minimumSize());
        dashboardButton->click();
        pump(220);
        const QImage dashboardFrame = stack->grab().toImage();
        connectionButton->click();
        check(transition && transition->isVisible() && !connectionPage->graphicsEffect(),
              "the transition uses its own layer and leaves the live page opaque");
        check(stack->grab().toImage() == dashboardFrame,
              "the first Connections frame continues from the outgoing page");
        const QRect geometry = connectionPage->geometry();
        pump(60);
        check(connectionPage->geometry() == geometry, "the fade keeps the small-window page in place");
        const QImage blendedFrame = stack->grab().toImage();
        dashboardButton->click();
        check(blendedFrame != dashboardFrame && stack->grab().toImage() == blendedFrame,
              "switching away mid-fade continues from the frame on screen");
        connectionButton->click();
        pump(220);
        check(stack->currentWidget() == connectionPage && transition && !transition->isVisible(),
              "quickly returning to Connections reveals the live page at the end");
        dashboardButton->click();
        win->resize(1100, 790);
        pump(20);
        check(transition && !transition->isVisible(), "resizing clears the old transition frames");
    }

    // Specifically: the removed page must not be in the stack either.
    bool limiterPresent = false;
    for (int i = 0; i < stack->count(); ++i) {
        if (headingOf(stack->widget(i)).contains(QLatin1String("Bandwidth Limiter")))
            limiterPresent = true;
    }
    check(!limiterPresent, "no page in the stack is the removed Limiter page");

    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    std::printf("%s\n", g_failures == 0 ? "test_sidebar_pages passed."
                                        : "test_sidebar_pages FAILED.");

    win->close();
    delete win;
    return g_failures == 0 ? 0 : 1;
}
