// Regression: showing the page during construction ran the backend check
// before the layout was attached and crashed in QWidget::setEnabled.
#include "../src/sandboxsettingswidget.h"

#include "llamasettings.h"

#include <QApplication>
#include <QCheckBox>
#include <QTest>

// The stubbed reasons, settable per test (tests/sandboxstatus_stub.cpp).
namespace LlamaCpp::SandboxStatus::Test {
extern QString unavailableReason;
extern QString backendMissingReason;
} // namespace LlamaCpp::SandboxStatus::Test

namespace LlamaCpp {

class SandboxWidgetTest : public QObject
{
    Q_OBJECT

private slots:
    void constructAndShow();
    void runtimeMissingKeepsPageEnabled();
    void backendMissingDisablesPage();
    void applyPersistsToggles();
};

void SandboxWidgetTest::constructAndShow()
{
    for (int i = 0; i < 2; ++i) {
        auto *widget = new SandboxSettingsWidget;
        widget->show();
        qApp->processEvents();
        widget->close();
        qApp->processEvents();
        delete widget;
    }
}

// The "wxc-exec not installed" warning must keep the page usable (issue 18):
// the runtime can be downloaded from this very page.
void SandboxWidgetTest::runtimeMissingKeepsPageEnabled()
{
    namespace Test = LlamaCpp::SandboxStatus::Test;
    const bool sandboxWasOn = settings().sandboxCommands();
    Test::unavailableReason
        = QStringLiteral("the Microsoft MXC runtime (wxc-exec) is not installed; "
                         "download it on the Llama Sandbox settings page");
    Test::backendMissingReason.clear();

    auto *widget = new SandboxSettingsWidget;
    widget->show();
    qApp->processEvents();
    auto *master = widget->findChild<QCheckBox *>(QStringLiteral("masterCheck"));
    auto *details = widget->findChild<QWidget *>(QStringLiteral("detailsContainer"));
    QVERIFY(master);
    QVERIFY(details);
    master->setChecked(true);
    qApp->processEvents();
    QVERIFY(master->isEnabled());
    QVERIFY(details->isEnabled());

    delete widget;
    Test::unavailableReason.clear();
    settings().sandboxCommands.setValue(sandboxWasOn);
}

void SandboxWidgetTest::backendMissingDisablesPage()
{
    namespace Test = LlamaCpp::SandboxStatus::Test;
    const bool sandboxWasOn = settings().sandboxCommands();
    Test::unavailableReason = Test::backendMissingReason
        = QStringLiteral("bubblewrap (bwrap) was not found");

    auto *widget = new SandboxSettingsWidget;
    widget->show();
    qApp->processEvents();
    auto *master = widget->findChild<QCheckBox *>(QStringLiteral("masterCheck"));
    auto *details = widget->findChild<QWidget *>(QStringLiteral("detailsContainer"));
    QVERIFY(master);
    QVERIFY(details);
    QVERIFY(!master->isEnabled());
    QVERIFY(!details->isEnabled());

    delete widget;
    Test::unavailableReason.clear();
    Test::backendMissingReason.clear();
    settings().sandboxCommands.setValue(sandboxWasOn);
}

// Regression: setValue() only updates the in-memory aspect; apply() must
// write the container to disk (the other llama.cpp pages already do).
// Without it, the toggles were lost on the next readSettings().
void SandboxWidgetTest::applyPersistsToggles()
{
    const bool wasSandbox = settings().sandboxCommands();
    const bool wasNetwork = settings().sandboxAllowNetwork();
    const bool wasProtectGit = settings().sandboxProtectGitDirs();

    auto *widget = new SandboxSettingsWidget;
    settings().sandboxCommands.setValue(!wasSandbox);
    settings().sandboxAllowNetwork.setValue(!wasNetwork);
    settings().sandboxProtectGitDirs.setValue(!wasProtectGit);
    widget->apply();

    // Reload from disk; the applied values must survive.
    settings().readSettings();
    QCOMPARE(settings().sandboxCommands(), !wasSandbox);
    QCOMPARE(settings().sandboxAllowNetwork(), !wasNetwork);
    QCOMPARE(settings().sandboxProtectGitDirs(), !wasProtectGit);

    delete widget;
    // Restore the original values on disk.
    settings().sandboxCommands.setValue(wasSandbox);
    settings().sandboxAllowNetwork.setValue(wasNetwork);
    settings().sandboxProtectGitDirs.setValue(wasProtectGit);
    settings().writeSettings();
}

} // namespace LlamaCpp

QTEST_MAIN(LlamaCpp::SandboxWidgetTest)
#include "sandboxwidget_test.moc"
