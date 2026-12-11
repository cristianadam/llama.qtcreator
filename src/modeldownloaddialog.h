#pragma once

#include "llamacatalog.h"

#include <QDialog>
#include <QSet>

class QNetworkAccessManager;
class QNetworkReply;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QTreeWidget;
class QTreeWidgetItem;

namespace LlamaCpp {

//! Browses the llama.app catalog and downloads a picked build through the running server (the server does the transfer);
//! a download outlives the dialog.
class ModelDownloadDialog : public QDialog
{
    Q_OBJECT
public:
    explicit ModelDownloadDialog(QWidget *parent = nullptr);
    ~ModelDownloadDialog();
    // Whether an open dialog shows the integrity result of \a modelId (the
    // settings page skips its own report box for it).
    static bool isShowingIntegrityResult(const QString &modelId);

private slots:
    void onCatalogReply();
    void onFilterTextChanged(const QString &text);
    void onSelectionChanged();
    void downloadSelected();
    void stopDownload();
    void onDownloadProgress(qint64 done, qint64 total);
    void onDownloadFinished(bool success, const QString &message);

private:
    void populateTree();
    void applyFilter(const QString &text);
    void setTreeItemStatus(QTreeWidgetItem *item, const QString &text);
    QTreeWidgetItem *findItem(const QString &id) const;
    void setDownloadUi(bool downloading);

    QNetworkAccessManager *m_network = nullptr;
    QNetworkReply *m_catalogReply = nullptr;
    QLineEdit *m_filter = nullptr;
    QTreeWidget *m_tree = nullptr;
    QLabel *m_status = nullptr;
    QProgressBar *m_progress = nullptr;
    QPushButton *m_downloadButton = nullptr;
    QPushButton *m_stopButton = nullptr;

    QList<CatalogFamily> m_families;
    // This machine's device-memory budget (hostmemory.h), used to mark builds
    // that will not fit.
    qint64 m_budgetBytes = 0;
    // The model ids the server already offers (marked installed).
    QSet<QString> m_installedIds;
    // The ids of interrupted downloads (status "incomplete"): resumable,
    // not installed.
    QSet<QString> m_incompleteIds;
    // The id of the last started download (the integrity result may arrive
    // after the download's own report).
    QString m_lastDownloadId;
    bool m_loading = false;
    bool m_downloading = false;
    bool m_verifying = false; // the post-download integrity check is running
    QTreeWidgetItem *m_downloadItem = nullptr;
};

} // namespace LlamaCpp
