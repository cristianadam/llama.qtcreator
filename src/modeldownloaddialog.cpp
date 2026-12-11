#include "modeldownloaddialog.h"

#include "hostmemory.h"
#include "llamaicons.h"
#include "llamasettings.h"
#include "llamaserver.h"
#include "llamaruntime.h"
#include "llamatr.h"
#include "modelintegrity.h"
#include "modellogos.h"

#include <coreplugin/icore.h>

#include <QDialogButtonBox>
#include <QFont>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPainter>
#include <QPalette>
#include <QProgressBar>
#include <QPushButton>
#include <QTreeWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <QScreen>

namespace LlamaCpp {

// The lucide mark of a modality ("text" is not marked).
static QChar modalityGlyph(const QString &modality)
{
    if (modality == QLatin1String("image"))
        return Lucide::Eye;
    if (modality == QLatin1String("audio"))
        return Lucide::Ear;
    if (modality == QLatin1String("video"))
        return Lucide::Video;
    return QChar();
}

// The modality marks as one pixmap (13 px gray, like the Server page's model list).
static QPixmap modalityMarksPixmap(const QStringList &modalities)
{
    QStringList marked;
    for (const QString &modality : modalities)
        if (!modalityGlyph(modality).isNull())
            marked << modality;
    if (marked.isEmpty())
        return {};
    const int size = 13;
    const int spacing = 4;
    const qreal dpr = QGuiApplication::primaryScreen()
                          ? QGuiApplication::primaryScreen()->devicePixelRatio()
                          : 1.0;
    const int width = marked.size() * size + (marked.size() - 1) * spacing;
    QPixmap pixmap(width * dpr, size * dpr);
    pixmap.setDevicePixelRatio(dpr);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::TextAntialiasing, true);
    for (int i = 0; i < marked.size(); ++i) {
        const QPixmap glyph = lucideGlyph(modalityGlyph(marked[i]), Qt::gray, size)
                                  .pixmap(size, size);
        painter.drawPixmap(i * (size + spacing), 0, glyph);
    }
    return pixmap;
}

// The ids of the downloads started by the open dialogs (the settings page
// skips its own report box when one of them shows the integrity result).
static QSet<QString> &openDialogDownloadIds()
{
    static QSet<QString> ids;
    return ids;
}

ModelDownloadDialog::~ModelDownloadDialog()
{
    openDialogDownloadIds().remove(m_lastDownloadId);
}

bool ModelDownloadDialog::isShowingIntegrityResult(const QString &modelId)
{
    return openDialogDownloadIds().contains(modelId);
}

ModelDownloadDialog::ModelDownloadDialog(QWidget *parent)
    : QDialog(parent)
    , m_network(new QNetworkAccessManager(this))
{
    setWindowTitle(Tr::tr("Download models"));
    resize(760, 500);

    m_status = new QLabel(this);
    m_status->setWordWrap(true);

    m_filter = new QLineEdit(this);
    m_filter->setClearButtonEnabled(true);
    m_filter->setPlaceholderText(Tr::tr("Filter the catalog..."));

    m_tree = new QTreeWidget(this);
    m_tree->setColumnCount(4);
    m_tree->setHeaderLabels({Tr::tr("Model"), Tr::tr("Details"), Tr::tr("Memory"), Tr::tr("Status")});
    m_tree->setRootIsDecorated(true);
    m_tree->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_tree->setSelectionMode(QAbstractItemView::SingleSelection);
    m_tree->setAlternatingRowColors(true);
    m_tree->setUniformRowHeights(true);
    // The name column sizes to its content; the wide details column (Stretch)
    // absorbs the extra space instead of squeezing the names.
    m_tree->header()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_tree->header()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_tree->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    m_tree->header()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    // On by default: the last section (Status) would otherwise absorb the
    // extra width of a resized dialog despite its ResizeToContents mode.
    m_tree->header()->setStretchLastSection(false);
    m_tree->header()->setMinimumSectionSize(60);

    m_progress = new QProgressBar(this);
    m_progress->setVisible(false);

    m_downloadButton = new QPushButton(Tr::tr("Download"), this);
    m_downloadButton->setIcon(lucideButtonIcon(Lucide::Download, m_downloadButton));
    m_downloadButton->setToolTip(Tr::tr(
        "The running server downloads the model from Hugging Face into its "
        "model cache and lists it afterwards. The quant is pinned by the "
        "selected build."));
    m_stopButton = new QPushButton(Tr::tr("Stop"), this);
    m_stopButton->setIcon(lucideButtonIcon(Lucide::Square, m_stopButton));
    m_stopButton->setVisible(false);
    QPushButton *closeButton = new QPushButton(Tr::tr("Close"), this);
    closeButton->setDefault(true);

    auto *buttons = new QHBoxLayout;
    buttons->addStretch();
    buttons->addWidget(m_downloadButton);
    buttons->addWidget(m_stopButton);
    buttons->addWidget(closeButton);

    auto *layout = new QVBoxLayout(this);
    layout->addWidget(m_status);
    layout->addWidget(m_filter);
    layout->addWidget(m_tree, 1);
    layout->addWidget(m_progress);
    layout->addLayout(buttons);

    for (const ServerModel &model : server().models()) {
        if (model.status == QLatin1String("incomplete"))
            m_incompleteIds.insert(model.id);
        else
            m_installedIds.insert(model.id);
    }
    // The budget accounts for the accelerators too (the probe is cached).
    m_budgetBytes = hostMemoryBudgetBytes(runtime().resolvedPath());

    connect(m_filter, &QLineEdit::textChanged, this, &ModelDownloadDialog::onFilterTextChanged);
    connect(m_tree, &QTreeWidget::currentItemChanged, this, &ModelDownloadDialog::onSelectionChanged);
    connect(m_downloadButton, &QPushButton::clicked, this, &ModelDownloadDialog::downloadSelected);
    connect(m_stopButton, &QPushButton::clicked, this, &ModelDownloadDialog::stopDownload);
    connect(closeButton, &QPushButton::clicked, this, &QDialog::accept);

    // The download runs in LlamaServer and outlives this dialog; an in-flight one is picked up on reopen.
    connect(&server(), &LlamaServer::downloadStarted, this, [this](const QString &modelId) {
        m_downloading = true;
        m_progress->setRange(0, 0);
        m_progress->setVisible(true);
        m_status->setText(Tr::tr("Downloading %1...").arg(modelId));
        setDownloadUi(true);
    });
    connect(&server(), &LlamaServer::downloadProgress, this, &ModelDownloadDialog::onDownloadProgress);
    connect(&server(), &LlamaServer::downloadFinished, this, &ModelDownloadDialog::onDownloadFinished);
    // The integrity check runs after the download's own report; the result
    // lands here (the dialog may already be closed, then it is dropped).
    connect(&integrity(), &ModelIntegrity::finished, this,
            [this](const QString &modelId, ModelIntegrity::Result result,
                   const QString &message) {
                if (modelId != m_lastDownloadId)
                    return;
                m_verifying = false;
                m_progress->setVisible(false);
                if (QTreeWidgetItem *item = findItem(modelId)) {
                    // The row says "Verifying..." while the check runs.
                    setTreeItemStatus(item, result == ModelIntegrity::Result::Failed
                                               ? Tr::tr("Verify failed")
                                               : Tr::tr("Installed"));
                }
                if (result == ModelIntegrity::Result::Failed) {
                    m_status->setText(Tr::tr("The download is complete, but the "
                                             "integrity check failed: %1 Remove "
                                             "the model on the Server settings "
                                             "page and download it again.")
                                         .arg(message));
                    return;
                }
                // Passed (or nothing verifiable): the message says it all.
                m_status->setText(message);
            });
    // The check's percent lands on the progress bar, like the download's.
    connect(&integrity(), &ModelIntegrity::progress, this,
            [this](const QString &modelId, const ModelIntegrity::Progress &progress) {
                if (!m_verifying || modelId != m_lastDownloadId)
                    return;
                m_progress->setRange(0, 100);
                m_progress->setValue(progress.percent);
                m_status->setText(progress.fileCount > 1
                                      ? Tr::tr("Verifying integrity: %1%% (%2 of %3 files)")
                                            .arg(progress.percent)
                                            .arg(progress.file)
                                            .arg(progress.fileCount)
                                      : Tr::tr("Verifying integrity: %1%").arg(progress.percent));
            });
    if (server().isDownloading()) {
        m_downloading = true;
        m_progress->setRange(0, 0);
        m_progress->setVisible(true);
        m_status->setText(Tr::tr("Downloading %1...").arg(server().downloadingModel()));
        setDownloadUi(true);
    }

    m_loading = true;
    m_status->setText(Tr::tr("Loading the llama.app model catalog..."));
    QNetworkRequest request(catalogUrl());
    m_catalogReply = m_network->get(request);
    connect(m_catalogReply, &QNetworkReply::finished, this, &ModelDownloadDialog::onCatalogReply);
}

void ModelDownloadDialog::onCatalogReply()
{
    QNetworkReply *reply = qobject_cast<QNetworkReply *>(sender());
    m_catalogReply = nullptr;
    if (!reply)
        return;
    const QByteArray data = reply->readAll();
    const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    reply->deleteLater();
    m_loading = false;
    if (reply->error() != QNetworkReply::NoError || code < 200 || code >= 300) {
        m_status->setText(Tr::tr(
                             "The model catalog could not be loaded%1. Check the network "
                             "connection and try again.")
                             .arg(code > 0 ? QStringLiteral(" (HTTP %1)").arg(code) : QString()));
        return;
    }
    m_families = parseCatalog(data);
    if (m_families.isEmpty()) {
        m_status->setText(Tr::tr("The model catalog is empty or could not be parsed."));
        return;
    }
    populateTree();
    m_status->setText(Tr::tr(
                         "The models of the llama.app catalog. Downloads run through the "
                         "running server into its model cache."));
    // The budget is context, not a headline: it lives in the tooltip, and the
    // fit marks it explains are in the Memory column.
    if (m_budgetBytes > 0) {
        m_status->setToolTip(Tr::tr(
                                 "The device memory budget on this machine is ~%1; "
                                 "builds that will not fit are marked in the Memory "
                                 "column.")
                                 .arg(formatByteSize(m_budgetBytes)));
    }
}

void ModelDownloadDialog::populateTree()
{
    m_tree->clear();
    for (const CatalogFamily &family : m_families) {
        auto *familyItem = new QTreeWidgetItem(m_tree);
        familyItem->setText(0, family.name);
        // The brand logo like the Server page's list; the family name is tried too (the brand may not carry a keyword).
        QString logoName = family.brand;
        if (modelLogoResource(logoName) == QLatin1String(":/images/llama.svg"))
            logoName = family.name;
        familyItem->setIcon(0, QIcon(modelLogoPixmap(logoName, 16,
                                                     m_tree->palette().color(QPalette::WindowText))));
        QString details = family.brand;
        if (!family.license.isEmpty())
            details += QStringLiteral(" \u00B7 ") + family.license;
        if (family.nonCommercial)
            details += QStringLiteral(" \u00B7 ") + Tr::tr("non-commercial");
        familyItem->setText(1, details);
        if (!family.description.isEmpty())
            familyItem->setToolTip(0, family.description);
        QFont bold = familyItem->font(0);
        bold.setBold(true);
        familyItem->setFont(0, bold);

        for (const CatalogSize &size : family.sizes) {
            auto *sizeItem = new QTreeWidgetItem(familyItem);
            sizeItem->setText(0, size.name);
            QStringList modalities;
            for (const QString &modality : size.inputModalities)
                if (modality != QLatin1String("text"))
                    modalities << modality;
            sizeItem->setText(1, size.params);
            const QPixmap marks = modalityMarksPixmap(size.inputModalities);
            if (!marks.isNull())
                // A QPixmap, not a QIcon: the icon role would clamp it to the 16 px icon size.
                sizeItem->setData(1, Qt::DecorationRole, marks);
            if (!modalities.isEmpty())
                sizeItem->setToolTip(1, modalities.join(QStringLiteral(", ")));

            for (const CatalogBuild &build : size.builds) {
                auto *buildItem = new QTreeWidgetItem(sizeItem);
                const QString id = build.serverModelId();
                buildItem->setText(0, build.quant);
                buildItem->setText(1, build.size);
                // Only the two warning tiers are marked, in the theme's gray: a
                // build that Fits gets no mark, so a multi-GB download is not
                // spent on a model that cannot run.
                const FitLevel fit = fitLevelForFileBytes(build.sizeBytes, m_budgetBytes);
                if (fit == FitLevel::MightFit || fit == FitLevel::NoWay) {
                    buildItem->setText(2, fit == FitLevel::NoWay ? Tr::tr("Won't fit")
                                                                 : Tr::tr("May be tight"));
                    // The whole row is gray, not just the mark cell.
                    for (int column = 0; column < m_tree->columnCount(); ++column)
                        buildItem->setForeground(column, QBrush(m_tree->palette().color(
                                                                  QPalette::PlaceholderText)));
                    QString tip = fit == FitLevel::NoWay
                                          ? Tr::tr("Estimated ~%1 in memory - over this "
                                                   "machine's ~%2 budget.")
                                                   .arg(formatByteSize(estimatedWeightBytes(build.sizeBytes)))
                                                   .arg(formatByteSize(m_budgetBytes))
                                          : Tr::tr("Estimated ~%1 in memory; this "
                                                   "machine's budget is ~%2.")
                                                   .arg(formatByteSize(estimatedWeightBytes(build.sizeBytes)))
                                                   .arg(formatByteSize(m_budgetBytes));
                    if (fit == FitLevel::MightFit)
                        tip += QLatin1Char(' ')
                               + Tr::tr("It may load with partial GPU offload, or not at all.");
                    buildItem->setToolTip(2, tip);
                }
                buildItem->setData(0, Qt::UserRole, id);
                buildItem->setData(0, Qt::UserRole + 1, build.sizeBytes);
                if (build.goodFirstModel)
                    buildItem->setToolTip(0, Tr::tr(
                                                 "A good first model: small, fast, and "
                                                 "multimodal."));
                // An interrupted download ("incomplete") is resumable, not
                // installed: the server keeps the partial files.
                const bool incomplete = m_incompleteIds.contains(id);
                const bool installed = !incomplete
                                       && (m_installedIds.contains(id)
                                           || m_installedIds.contains(build.repo));
                setTreeItemStatus(buildItem,
                                  incomplete ? Tr::tr("Resume")
                                            : installed ? Tr::tr("Installed")
                                                        : Tr::tr("Download"));
            }
        }
        familyItem->setExpanded(true);
    }
    applyFilter(m_filter->text());
}

void ModelDownloadDialog::setTreeItemStatus(QTreeWidgetItem *item, const QString &text)
{
    item->setText(3, text);
}

QTreeWidgetItem *ModelDownloadDialog::findItem(const QString &id) const
{
    for (int i = 0; i < m_tree->topLevelItemCount(); ++i) {
        QTreeWidgetItem *family = m_tree->topLevelItem(i);
        for (int j = 0; j < family->childCount(); ++j) {
            QTreeWidgetItem *child = family->child(j);
            if (child->data(0, Qt::UserRole).toString() == id)
                return child;
        }
    }
    return nullptr;
}

void ModelDownloadDialog::applyFilter(const QString &text)
{
    const QString needle = text.trimmed().toLower();
    for (int i = 0; i < m_tree->topLevelItemCount(); ++i) {
        auto *family = m_tree->topLevelItem(i);
        const bool familyMatch = needle.isEmpty()
                                 || family->text(0).contains(needle, Qt::CaseInsensitive)
                                 || family->text(1).contains(needle, Qt::CaseInsensitive);
        bool anySize = false;
        for (int j = 0; j < family->childCount(); ++j) {
            auto *size = family->child(j);
            const bool sizeMatch = familyMatch
                                   || size->text(0).contains(needle, Qt::CaseInsensitive);
            bool anyBuild = false;
            for (int k = 0; k < size->childCount(); ++k) {
                auto *build = size->child(k);
                const bool show = sizeMatch
                                  || build->text(0).contains(needle, Qt::CaseInsensitive);
                build->setHidden(!show);
                if (show)
                    anyBuild = true;
            }
            size->setHidden(!anyBuild);
            if (anyBuild)
                anySize = true;
        }
        family->setHidden(!anySize);
    }
}

void ModelDownloadDialog::onFilterTextChanged(const QString &text)
{
    if (!m_loading)
        applyFilter(text);
}

void ModelDownloadDialog::onSelectionChanged()
{
    if (m_downloading)
        return;
    auto *item = m_tree->currentItem();
    const QString id = item ? item->data(0, Qt::UserRole).toString() : QString();
    // Only build rows (the ones carrying a "repo:quant" id) are downloadable.
    // An interrupted download is resumable; a fully offered model is not.
    const bool incomplete = !id.isEmpty() && m_incompleteIds.contains(id);
    const bool installed = !incomplete
                           && (m_installedIds.contains(id)
                               || m_installedIds.contains(id.section(QLatin1Char(':'), 0, 0)));
    m_downloadButton->setEnabled(!id.isEmpty() && (incomplete || !installed));
    m_downloadButton->setText(incomplete ? Tr::tr("Resume") : Tr::tr("Download"));
}

void ModelDownloadDialog::setDownloadUi(bool downloading)
{
    m_downloadButton->setEnabled(!downloading);
    m_stopButton->setVisible(downloading);
}

void ModelDownloadDialog::downloadSelected()
{
    auto *item = m_tree->currentItem();
    const QString modelId = item->data(0, Qt::UserRole).toString();
    if (modelId.isEmpty())
        return;
    // The volume check before a multi-GB transfer: the server downloads into
    // the Hugging Face cache.
    const qint64 sizeBytes = item->data(0, Qt::UserRole + 1).toLongLong();
    // The memory check before a multi-GB transfer: a NoWay build likely fails to load.
    if (fitLevelForFileBytes(sizeBytes, m_budgetBytes) == FitLevel::NoWay) {
        auto *confirm = new QMessageBox(
                QMessageBox::Warning, Tr::tr("Model may not fit this machine"),
                Tr::tr("This model needs an estimated ~%1 in memory, over this "
                       "machine's ~%2 budget. It may fail to load or run very "
                       "slowly.\n\nDownload anyway?")
                        .arg(formatByteSize(estimatedWeightBytes(sizeBytes)))
                        .arg(formatByteSize(m_budgetBytes)),
                QMessageBox::Yes | QMessageBox::No, this);
        // The safe answer is the default: Enter/Escape must not start a download.
        confirm->setDefaultButton(QMessageBox::No);
        confirm->exec();
        if (confirm->result() != QMessageBox::Yes)
            return;
    }
    const QString diskError = diskSpaceError(sizeBytes, hfHubCacheDir());
    if (!diskError.isEmpty()) {
        QMessageBox::warning(this, Tr::tr("Not enough disk space"), diskError);
        return;
    }
    const bool resuming = m_incompleteIds.contains(modelId);
    m_downloadItem = item;
    m_lastDownloadId = modelId;
    openDialogDownloadIds().insert(modelId);
    setTreeItemStatus(item, resuming ? Tr::tr("Resuming...") : Tr::tr("Starting..."));
    server().downloadModel(modelId);
}

void ModelDownloadDialog::stopDownload()
{
    server().cancelDownload();
}

void ModelDownloadDialog::onDownloadProgress(qint64 done, qint64 total)
{
    if (!m_downloading)
        return;
    if (total > 0) {
        m_progress->setRange(0, 100);
        m_progress->setValue(int(done * 100 / total));
        m_status->setText(Tr::tr("Downloading: %1 of %2")
                              .arg(formatByteSize(done))
                              .arg(formatByteSize(total)));
    } else {
        m_progress->setRange(0, 0);
        m_status->setText(Tr::tr("Downloading: %1...").arg(formatByteSize(done)));
    }
}

void ModelDownloadDialog::onDownloadFinished(bool success, const QString &message)
{
    if (!m_downloading)
        return;
    m_downloading = false;
    m_progress->setVisible(false);
    m_status->setText(message);
    if (m_downloadItem) {
        if (success) {
            const QString id = m_downloadItem->data(0, Qt::UserRole).toString();
            m_installedIds.insert(id);
            m_incompleteIds.remove(id);
            // The post-download check starts right after this signal; the row
            // says "Verifying..." until its result lands (see the connects).
            setTreeItemStatus(m_downloadItem, Tr::tr("Verifying..."));
            m_verifying = true;
            m_progress->setRange(0, 0);
            m_progress->setVisible(true);
            m_status->setText(Tr::tr("Verifying %1...").arg(id));
            server().refreshModels();
            // A dropped check (one is already running) never reports: fall back
            // to "Installed"; a started one is already busy when this timer fires.
            QTimer::singleShot(0, this, [this, id] {
                if (m_verifying && !integrity().isChecking(id)) {
                    m_verifying = false;
                    m_progress->setVisible(false);
                    if (QTreeWidgetItem *item = findItem(id))
                        setTreeItemStatus(item, Tr::tr("Installed"));
                }
            });
        } else {
            setTreeItemStatus(m_downloadItem, Tr::tr("Failed"));
        }
        m_downloadItem = nullptr;
    }
    setDownloadUi(false);
    onSelectionChanged();
}

} // namespace LlamaCpp
