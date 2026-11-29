#pragma once

#include <utils/layoutbuilder.h>

#include <QCheckBox>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QWidget>

#include <coreplugin/dialogs/ioptionspage.h>

namespace Utils {
class InfoLabel;
}

namespace LlamaCpp {

//! The "Sandbox" settings page: the master "Sandbox commands" toggle plus
//! the sandbox details (directories, network policy, Windows MXC runtime).
class SandboxSettingsWidget : public Core::IOptionsPageWidget
{
    Q_OBJECT
public:
    explicit SandboxSettingsWidget();
    void apply() override;
    void cancel() override;

private:
    // One directory list with its caption and Add / Remove buttons. The
    // Add button opens a directory chooser; items are editable in place.
    struct DirList
    {
        QLabel *label = nullptr;
        QListWidget *list = nullptr;
        QPushButton *addButton = nullptr;
        QPushButton *removeButton = nullptr;
    };
    DirList makeDirList(const QString &caption, const QString &tooltip);
    // Read the items of a list back into the matching setting.
    void saveLists();
    // (Re)populate the lists and the network toggle from the settings.
    void loadFromSettings();
    // Enable / disable the detail controls from the master toggle state.
    void applyMasterState();
    // Show the warning while the sandbox is unusable; disable the controls
    // only while the backend cannot be installed from this page.
    void updateBackendWarning();

    // UI
    QCheckBox *m_masterCheck = nullptr;
    Utils::InfoLabel *m_backendWarning = nullptr;
    QCheckBox *m_gitCheck = nullptr; // protect .git directories (off by default)
    QCheckBox *m_networkCheck = nullptr;
    DirList m_writable;
    DirList m_readOnly;
    DirList m_denyRead;
    QWidget *m_detailsContainer = nullptr; // the groups gated by the master
    // Windows runtime group (shown on supported platforms only): the
    // status line and the download button (the path chooser is the
    // mxcPath aspect of the settings).
    QLabel *m_mxcStatus = nullptr;
    QPushButton *m_mxcDownloadButton = nullptr;
};

} // namespace LlamaCpp
