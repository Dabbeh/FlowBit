#include <QComboBox>
#include <QStackedWidget>
#include <QTableWidget>
#include <QScrollArea>
#include "mainwindow.h"
#include "appmonitor.h"
#include "settingsstore.h"
#include "speedmonitor.h"
#include "throttleengine.h"
#include "usagetracker.h"
#include "theme.h"
#include <QApplication>
#include <QElapsedTimer>
#include <QFontDatabase>
#include <QLabel>
#include <QPushButton>
#include <QTemporaryDir>
#include <QThread>
#include <cstdio>

void pump()
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 180) {
        QApplication::processEvents();
        QThread::msleep(2);
    }
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    for (const char *font : {"segoeui.ttf", "segoeuib.ttf", "consola.ttf", "consolab.ttf"})
        QFontDatabase::addApplicationFont(QStringLiteral("C:/Windows/Fonts/") + QString::fromLatin1(font));
    net::theme::setMode(net::theme::Mode::Dark);
    QTemporaryDir fixture;
    net::SettingsStore store(fixture.path());
    net::Settings settings;
    settings.checkForUpdates = false;
    settings.closeToTray = false;
    store.save(settings);
    net::ThrottleEngine engine;
    net::SpeedMonitor speed;
    net::UsageTracker usage;
    usage.setDataDirectory(fixture.path());
    net::MainWindow window(&store, &engine, &speed, &usage);
    window.findChild<net::AppMonitor *>()->stop();
    speed.stop();
    QDate now = QDate::currentDate();
    QDate month = QDate(now.year(),now.month(),1).addMonths(-24);
    usage.m_today = now;
    const auto put = [&](QDate d, quint64 down, quint64 up) {
        auto key = d.toString(Qt::ISODate);
        usage.m_days[key] = {d,down,up};
        usage.m_dirtyMonths.insert(key.left(7));
        usage.m_appDays[key]["test.exe"] = {"test.exe","Example",down/2,up};
        usage.m_appDays[key]["small.exe"] = {"small.exe","Browser",down/4,0};
        usage.m_appDaysDirty.insert(key.left(7));
    };
    put(month,100000000,20000000);
    put(month.addMonths(1).addDays(-1),200000000,30000000);
    put(month.addMonths(1),400000000,0);
    put(month.addMonths(-1),900000000,0);
    if (usage.flush()) return 2;
    usage.load(settings.usage);
    usage.addSample(123,456);
    window.resize(880,650);
    window.show();
    window.m_pages->setCurrentWidget(window.m_statisticsPage);
    window.refreshStatistics();
    auto *period=window.m_statPeriod;
    if(period->count()!=4 || period->findData(month)<1) return 3;
    period->setCurrentIndex(period->findData(month));
    usage.addSample(1,1);
    pump();
    auto totals=usage.totalsBetween(month,month.addMonths(1).addDays(-1));
    auto apps=usage.appUsageBetween(month,month.addMonths(1).addDays(-1));
    if(totals.down!=300000000 || totals.up!=50000000 || apps.size()!=2 || apps.first().total()!=200000000) return 4;
    if(period->currentData().toDate()!=month || window.m_appUsageTable->rowCount()!=3 || window.m_appUsageTable->item(0,0)->text()!="Example") return 5;

    if(!window.m_monthTop->isVisible() || window.m_statQuota->isVisible() || window.m_cycleControls->isVisible()
        || !window.m_monthTop->text().contains("Example") || !window.m_monthAverage->text().contains("2 recorded")
        || totals.peakBytes!=230000000 || totals.peakDate!=month.addMonths(1).addDays(-1)) return 8;
    window.m_statisticsPage->grab().save("build/tests/month-page.png");
    auto original=window.m_monthTotal->text();
    period->setCurrentIndex(period->findData(month.addMonths(1)));
    if(window.m_monthTotal->text()==original || !window.m_monthAverage->text().contains("1 recorded")) return 9;
    period->setCurrentIndex(0);
    if(window.m_monthTop->isVisible() || !window.m_statQuota->isVisible() || !window.m_cycleControls->isVisible()) return 10;
    if(usage.cycleTotalBytes()!=581 || !window.m_appUsageTable->isHidden()) return 6;
    usage.resetAllUsage();
    window.refreshStatistics();
    if(period->count()!=2) return 7;
    puts("PASS retention, adjacent months, restart, totals, top app, remainder, live selection, cycle isolation and reset");
}
