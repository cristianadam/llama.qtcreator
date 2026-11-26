#pragma once

#include <coreplugin/ioutputpane.h>

namespace Core {
class OutputWindow;
}

namespace LlamaCpp {

// The "llama.cpp" output pane: the managed server's terminal output (the start command line,
// then the server's log), filterable and clearable. ANSI colors are decoded by the output window.
class LlamaOutputPane : public Core::IOutputPane
{
    Q_OBJECT

public:
    explicit LlamaOutputPane(QObject *parent = nullptr);
    ~LlamaOutputPane() override;

private:
    QWidget *outputWidget(QWidget *parent) override;
    const QList<Core::OutputWindow *> outputWindows() const override;
    void clearContents() override;
    bool canFocus() const override;
    bool hasFocus() const override;
    void setFocus() override;
    bool canNext() const override;
    bool canPrevious() const override;
    void goToNext() override;
    void goToPrev() override;
    bool canNavigate() const override;
    bool hasFilterContext() const override;
    void updateFilter() override;

    Core::OutputWindow *m_widget = nullptr;
};

LlamaOutputPane &llamaOutputPane();

} // namespace LlamaCpp
