// Regression: showing the page during construction ran the backend check
// before the layout was attached and crashed in QWidget::setEnabled.
#include "../src/sandboxsettingswidget.h"

#include <QApplication>
#include <QTest>

namespace LlamaCpp {

class SandboxWidgetTest : public QObject
{
    Q_OBJECT

private slots:
    void constructAndShow();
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

} // namespace LlamaCpp

QTEST_MAIN(LlamaCpp::SandboxWidgetTest)
#include "sandboxwidget_test.moc"
