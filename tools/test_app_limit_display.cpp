#include "applimiterpage.h"
#include "applimitengine.h"
#include "appruledialog.h"
#include "rateeditor.h"
#include "speedoverlay.h"
#include "theme.h"
#include <QApplication>
#include <QCheckBox>
#include <QDateTime>
#include <QFileInfo>
#include <QLabel>
#include <QImage>
#include <QLineEdit>
#include <QPushButton>
#include <QSignalSpy>
#include <QTimer>
#include <QTest>
#include <cstdio>

using namespace net;

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    int failures = 0;
    auto check = [&](bool ok, const char *message) {
        std::printf("%s: %s\n", ok ? "PASS" : "FAIL", message);
        failures += !ok;
    };
    constexpr RateBps mb = 1024 * 1024;
    AppRule rule;
    rule.id = 42;
    rule.exe = QStringLiteral("test.exe");
    rule.down = mb;
    rule.up = mb / 4;
    Rule window;
    window.enabled = true;
    window.days = 0x7f;
    const auto now = QDateTime::currentDateTime();
    window.from = now.addSecs(-120).time().toString(QStringLiteral("HH:mm"));
    window.to = now.addSecs(120).time().toString(QStringLiteral("HH:mm"));
    window.down = 2 * mb;
    window.up = mb / 2;
    rule.windows.append(window);
    AppLimitEngine engine; // No driver handles are opened by setRules/refresh.
    AppLimiterPage page(&engine);
    page.setRules({rule});
    auto values = [&] {
        auto *card = page.findChild<AppLimitCard *>();
        return card->findChildren<QLabel *>(QStringLiteral("limitValue"));
    };
    auto shown = [&](RateBps down, RateBps up) {
        const auto labels = values();
        return labels.size() == 2
            && labels[0]->text() == theme::formatBytesPerSec(double(down))
            && labels[1]->text() == theme::formatBytesPerSec(double(up));
    };
    engine.setRules({rule});
    check(shown(2 * mb, mb / 2), "engine notification replaces base 1 MB/s with scheduled 2 MB/s");
    check(!engine.isRunning(), "display test does not enable traffic enforcement");
    rule.windows[0].down = 3 * mb;
    engine.setRules({rule});
    check(shown(3 * mb, mb / 2), "editing a running schedule refreshes both displayed rates");
    rule.windows[0].up = kUnlimited;
    engine.setRules({rule});
    check(shown(3 * mb, mb / 4), "unspecified schedule upload inherits the saved upload rate");
    rule.windows[0].enabled = false;
    engine.setRules({rule});
    page.setRules({rule});
    check(shown(3 * mb, mb / 4), "a saved schedule retains its configured rates when inactive");
    rule.windows[0].enabled = true;
    engine.setRules({rule});
    check(shown(3 * mb, mb / 4), "entering the schedule updates the existing card without rebuilding it");
    engine.refresh();
    check(shown(3 * mb, mb / 4), "periodic refresh keeps the scheduled rate visible");
    check(rule.down == mb && rule.up == mb / 4, "display updates preserve saved base limits");
    rule.windows.clear();
    engine.setRules({rule});
    page.setRules({rule});
    check(shown(mb, mb / 4), "removing all schedules restores the original limits");

    // Exact screenshot case: the app has a 256 KB/s base rate, but the saved
    // 07:00-09:00 schedule says 384 KB/s. At 15:02 the configured card must still
    // agree with the Schedule dialog, while its status says Outside its schedule.
    rule.down = 256 * 1024;
    rule.up = mb;
    window.from = QStringLiteral("07:00");
    window.to = QStringLiteral("09:00");
    window.down = 384 * 1024;
    window.up = mb;
    rule.windows = {window};
    const QDateTime afternoon(QDate(2026, 10, 30), QTime(15, 2));
    auto state = AppLimitEngine::evaluate(rule, afternoon);
    AppLimitCard card(rule, state, true);
    auto cardShows = [&](RateBps down) {
        const auto labels = card.findChildren<QLabel *>(QStringLiteral("limitValue"));
        return labels.size() == 2 && labels[0]->text() == theme::formatBytesPerSec(double(down))
            && labels[1]->text() == theme::formatBytesPerSec(double(mb));
    };
    auto hasText = [&](const QString &part) {
        for (auto *label : card.findChildren<QLabel *>())
            if (label->text().contains(part)) return true;
        return false;
    };
    check(cardShows(384 * 1024), "07:00-09:00 schedule shows 384 KB/s at 15:02, matching its dialog");
    check(hasText(QStringLiteral("Outside its schedule")) && !state.active,
          "schedule preview does not falsely report enforcement outside its hours");
    Rule second = window;
    second.from = QStringLiteral("14:00");
    second.to = QStringLiteral("16:00");
    second.down = 512 * 1024;
    rule.windows.append(second);
    state = AppLimitEngine::evaluate(rule, afternoon);
    card.setRule(rule, state, true);
    check(cardShows(512 * 1024) && hasText(QStringLiteral("14:00")),
          "an active second schedule shows its own rates and hours together");
    rule.windows[0].enabled = false;
    state = AppLimitEngine::evaluate(rule, QDateTime(afternoon.date(), QTime(20, 0)));
    card.setRule(rule, state, true);
    check(cardShows(512 * 1024) && hasText(QStringLiteral("14:00")),
          "outside all hours the first enabled schedule is previewed consistently");
    rule.windows.clear();
    state = AppLimitEngine::evaluate(rule, afternoon);
    card.setRule(rule, state, true);
    check(cardShows(256 * 1024) && hasText(QStringLiteral("Always on")),
          "with no schedule the screenshot case shows its original 256 KB/s limit");

    AppRule game;
    game.path = QCoreApplication::applicationFilePath();
    game.exe = QStringLiteral("game.exe");
    AppRuleDialog editor(game, false);
    for (auto *checkbox : editor.findChildren<QCheckBox *>()) {
        if (checkbox->text().startsWith(QStringLiteral("Game priority")))
            checkbox->setChecked(true);
    }
    const auto background = editor.findChildren<RateEditor *>();
    check(background.size() == 2, "the app editor exposes separate background limits");
    if (background.size() == 2) {
        background[0]->setRate(384 * 1024);
        background[1]->setRate(64 * 1024);
    }
    for (auto *button : editor.findChildren<QPushButton *>()) {
        if (button->text() == QStringLiteral("Save"))
            button->click();
    }
    const auto priorityRule = editor.rule();
    check(editor.result() == QDialog::Accepted && priorityRule.gamePriority
              && priorityRule.down == kUnlimited && priorityRule.up == kUnlimited,
          "a game can be prioritized without imposing a cap on the game itself");
    check(priorityRule.backgroundDown == 384 * 1024 && priorityRule.backgroundUp == 64 * 1024,
          "saving the game keeps the background rates separate from its own limits");

    for (const auto key : {Qt::Key_Return, Qt::Key_Enter}) {
        AppRule original;
        original.id = 71;
        original.path = QCoreApplication::applicationFilePath();
        original.exe = QFileInfo(original.path).fileName();
        original.down = mb;
        AppRuleDialog dialog(original, false);
        QLineEdit *download = nullptr;
        for (auto *field : dialog.findChildren<QLineEdit *>()) {
            if (field->placeholderText() == QStringLiteral("Unlimited")) {
                download = field;
                break;
            }
        }
        QPushButton *browse = nullptr;
        for (auto *button : dialog.findChildren<QPushButton *>()) {
            if (button->text() == QStringLiteral("Browse..."))
                browse = button;
        }
        check(download && browse, "the edit dialog exposes download and browse controls");
        if (!download || !browse)
            continue;
        QSignalSpy browseClicks(browse, &QPushButton::clicked);
        // A misplaced default button would open a native file picker. Close it
        // on the next event so the regression reports failure instead of hanging.
        QObject::connect(browse, &QPushButton::clicked, &dialog, [&dialog] {
            QTimer::singleShot(0, &dialog, [] {
                if (auto *modal = qobject_cast<QDialog *>(QApplication::activeModalWidget()))
                    modal->reject();
            });
        });
        dialog.show();
        download->setFocus();
        app.processEvents();
        download->selectAll();
        QTest::keyClicks(download, "2");
        QTest::keyClick(download, key);
        check(dialog.result() == QDialog::Accepted && browseClicks.isEmpty()
                  && dialog.rule().id == original.id && dialog.rule().exe == original.exe
                  && dialog.rule().down == 2 * mb,
              "Enter saves the edited speed for the same app without opening Browse");
    }

    SpeedOverlay overlay;
    overlay.setRates(QStringLiteral("1.00 MB/s"), QStringLiteral("64 KB/s"));
    bool downShown = false, upShown = false;
    for (auto *label : overlay.findChildren<QLabel *>()) {
        downShown |= label->text() == QStringLiteral("1.00 MB/s");
        upShown |= label->text() == QStringLiteral("64 KB/s");
    }
    check(downShown && upShown, "the overlay shows both live directions");
    check(overlay.windowFlags().testFlag(Qt::WindowStaysOnTopHint)
              && overlay.windowFlags().testFlag(Qt::WindowDoesNotAcceptFocus)
              && overlay.testAttribute(Qt::WA_ShowWithoutActivating),
          "the overlay stays on top without taking focus from the game");
    overlay.show();
    app.processEvents();
    const QImage overlayImage = overlay.grab().toImage();
    const int right = overlayImage.width() - 1;
    const int bottom = overlayImage.height() - 1;
    check(!overlayImage.isNull() && overlayImage.pixelColor(0, 0).alpha() == 0
              && overlayImage.pixelColor(right, 0).alpha() == 0
              && overlayImage.pixelColor(0, bottom).alpha() == 0
              && overlayImage.pixelColor(right, bottom).alpha() == 0
              && overlayImage.pixelColor(overlayImage.width() / 2, bottom / 2).alpha() == 255,
          "the floating overlay has transparent corners and an opaque interior");
    std::printf("%d failures\n", failures);
    return failures ? 1 : 0;
}
