#include "toolsettingswidget.h"
#include "llamasettings.h"
#include "llamatr.h"
#include "llamasyntaxhighlighter.h"
#include "tools/bash_tool.h"
#include "tools/factory.h"
#include "tools/mcpbridge.h"
#include "tools/niubash.h"
#include "tools/ripgrep.h"
#include "tools/tool_utils.h"

#include <coreplugin/icore.h>

#include <QtTaskTree/QTaskTree>
#include <QtTaskTree/qtasktreerunner.h>

#include <texteditor/fontsettings.h>

#include <utils/fancylineedit.h>
#include <utils/hostosinfo.h>
#include <utils/qtcassert.h>

#include <QFileDialog>
#include <QHash>
#include <QHBoxLayout>
#include <QHeaderView>

#include <algorithm>
#include <limits>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPoint>
#include <QRegularExpression>

using namespace Utils;

namespace LlamaCpp {

namespace {

// The full tool descriptions can be very long (e.g. edit_file) and would blow
// up the list. Show a short summary in the tree; the full description and the
// complete JSON definition are available in the detail pane.
QString elideForList(const QString &text, int maxLength = 100)
{
    QString result = text;
    while (result.contains(QStringLiteral("\n")))
        result.replace(QStringLiteral("\n"), QStringLiteral(" "));

    if (result.length() <= maxLength)
        return result;

    // Prefer a sentence boundary, then a word boundary, else a hard cut.
    int cut = result.lastIndexOf(QLatin1Char('.'), maxLength);
    if (cut < 20)
        cut = result.lastIndexOf(QLatin1Char(' '), maxLength);
    if (cut < 20)
        cut = maxLength;
    return result.left(cut).trimmed() + QStringLiteral("...");
}

} // namespace

ToolsSettingsWidget::ToolsSettingsWidget()
{
    // Filter line edit, same pattern as the MIME types settings page.
    auto filterLineEdit = new FancyLineEdit(this);
    filterLineEdit->setObjectName(QStringLiteral("filterLineEdit"));
    filterLineEdit->setFiltering(true);

    m_view = new QTreeView(this);
    m_view->setUniformRowHeights(true);
    m_view->setHeaderHidden(false);
    m_view->viewport()->installEventFilter(this);

    m_detailEdit = new QTextEdit(this);
    m_detailEdit->setReadOnly(true);
    m_detailEdit->setWordWrapMode(QTextOption::NoWrap);
    m_detailEdit->setPlaceholderText(Tr::tr("Select a tool to view its definition"));

    // Show the tool definitions in the editor's fixed font, with JSON
    // syntax highlighting (the same "JSON" definition and color scheme the
    // Qt Creator editor uses).
    m_detailEdit->setFont(TextEditor::globalFontSettings().data().font());
    m_jsonHighlighter = new ToolsJsonHighlighter(m_detailEdit->document());

    // model
    m_model = new TreeModel<>(m_view);
    m_model->setHeader({Tr::tr("Tool"), Tr::tr("Description")});

    m_filterModel = new ToolsFilterModel(m_view);
    m_filterModel->setSourceModel(m_model);
    m_filterModel->setFilterRole(Qt::DisplayRole);
    m_filterModel->setFilterCaseSensitivity(Qt::CaseInsensitive);

    m_view->setModel(m_filterModel);
    m_view->header()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_view->header()->setSectionResizeMode(1, QHeaderView::Stretch);

    fillModel();

    // ripgrep group: the search/find tools run ripgrep, which is not always installed.
    // A pinned release can be downloaded here, or a local rg can be pointed to.
    using namespace Layouting;
    m_ripgrepStatus = new QLabel(this);
    m_ripgrepStatus->setWordWrap(true);
    m_ripgrepDownloadButton = new QPushButton(Tr::tr("Download..."), this);

    // Working directory: the directory the chat tools operate in; an empty field
    // means the startup project's directory (shown as placeholder). Reset... clears the override.
    auto *workdirBrowseButton = new QPushButton(Tr::tr("Browse..."), this);
    connect(workdirBrowseButton,
            &QPushButton::clicked,
            this,
            [this] {
                const QString dir = QFileDialog::getExistingDirectory(
                        this,
                        Tr::tr("Select Working Directory"),
                        toolsWorkingDirectory().toUserOutput());
                if (!dir.isEmpty())
                    setToolsWorkingDirectory(dir);
            });
    const auto showWorkdir = [this] {
        settings().workingDirectory.setPlaceHolderText(
                toolsWorkingDirectory().toUserOutput());
    };
    showWorkdir();
    connect(&settings().workingDirectory,
            &Utils::BaseAspect::changed,
            this,
            showWorkdir);
    auto *workdirResetButton = new QPushButton(Tr::tr("Reset..."), this);
    workdirResetButton->setToolTip(Tr::tr(
        "Reset the working directory to the startup project's directory "
        "(clears the override) or to the default projects directory."));
    connect(workdirResetButton,
            &QPushButton::clicked,
            this,
            [this, workdirResetButton, showWorkdir] {
                if (execWorkingDirectoryResetMenu(
                        this,
                        workdirResetButton->mapToGlobal(
                                QPoint(0, workdirResetButton->height()))))
                    showWorkdir();
            });

    // The path chooser is for an rg of one's own; when it is empty the one
    // on the PATH (or the downloaded one) is taken, and showing that as the
    // placeholder is what tells where it came from.
    const auto showRipgrep = [this] {
        const Utils::FilePath inUse = Tools::Ripgrep::resolvedPath();
        m_ripgrepStatus->setText(inUse.isEmpty()
            ? Tr::tr("The search and find tools use ripgrep, which is not "
                     "installed on this system.")
            : Tr::tr("The search and find tools use ripgrep."));
        settings().ripgrepPath.setPlaceHolderText(inUse.toUserOutput());
    };
    showRipgrep();
    connect(&settings().ripgrepPath, &Utils::BaseAspect::changed, this, showRipgrep);

    const auto ripgrepDownloader = std::make_shared<QtTaskTree::QSingleTaskTreeRunner>();
    connect(m_ripgrepDownloadButton,
            &QPushButton::clicked,
            m_ripgrepDownloadButton,
            [this, showRipgrep, ripgrepDownloader] {
                if (ripgrepDownloader->isRunning())
                    return;
                m_ripgrepDownloadButton->setEnabled(false);
                ripgrepDownloader->start({Tools::Ripgrep::downloadRecipe()}, {},
                                         [this, showRipgrep, ripgrepDownloader](
                                             QtTaskTree::DoneWith result) {
                                             m_ripgrepDownloadButton->setEnabled(true);
                                             if (result == QtTaskTree::DoneWith::Success)
                                                 settings().ripgrepPath.setValue(
                                                     Tools::Ripgrep::downloadedPath());
                                             showRipgrep();
                                         });
            });

    auto *ripgrepGroup = Group{
        title(Tr::tr("ripgrep")),
        Column{
            m_ripgrepStatus,
            settings().ripgrepPath,
            Row{m_ripgrepDownloadButton, st},
        },
    }.emerge();

    // Windows only: the bash tool runs the bash the field points at (Git Bash when empty).
    // Git Bash cannot initialize inside the Windows sandbox (microsoft/mxc#1061); niubash can.
    m_niubashStatus = new QLabel(this);
    m_niubashStatus->setWordWrap(true);
    m_niubashDownloadButton = new QPushButton(Tr::tr("Download..."), this);
    auto *bashResetButton = new QPushButton(Tr::tr("Reset..."), this);
    bashResetButton->setToolTip(Tr::tr(
        "Switch the bash tool between Git Bash (the default, cleared from "
        "the field) and the downloaded niubash (the only bash that runs in "
        "the Windows sandbox)."));

    const auto showBash = [this] {
        const Utils::FilePath inUse = settings().bashPath().isEmpty()
            ? Tools::defaultGitBash()
            : settings().bashPath();
        // The field already shows which bash is in use; the status line adds the
        // missing-bash error and the sandbox caveat (Git Bash fails, niubash works).
        if (inUse.isEmpty()) {
            m_niubashStatus->setText(Tr::tr("No bash shell found. Install Git "
                                            "for Windows (https://git-scm.com/download/win) "
                                            "or add a bash to PATH, or download "
                                            "niubash below."));
        } else if (inUse == Tools::defaultGitBash()) {
            m_niubashStatus->setText(Tr::tr(
                "The default bash (Git Bash) cannot initialize inside the "
                "Windows sandbox (microsoft/mxc#1061). Download niubash to "
                "run the bash tool in the sandbox."));
        } else {
            m_niubashStatus->setText(Tr::tr(
                "This bash can initialize inside the Windows sandbox."));
        }
        settings().bashPath.setPlaceHolderText(Tools::defaultGitBash().toUserOutput());
    };
    showBash();
    connect(&settings().bashPath, &Utils::BaseAspect::changed, this, showBash);

    connect(bashResetButton,
            &QPushButton::clicked,
            this,
            [this, bashResetButton, showBash] {
                if (execBashResetMenu(
                        this,
                        bashResetButton->mapToGlobal(
                                QPoint(0, bashResetButton->height()))))
                    showBash();
            });

    const auto niubashDownloader = std::make_shared<QtTaskTree::QSingleTaskTreeRunner>();
    connect(m_niubashDownloadButton,
            &QPushButton::clicked,
            m_niubashDownloadButton,
            [this, showBash, niubashDownloader] {
                if (niubashDownloader->isRunning())
                    return;
                m_niubashDownloadButton->setEnabled(false);
                niubashDownloader->start({Tools::Niubash::downloadRecipe()}, {},
                                         [this, showBash, niubashDownloader](
                                             QtTaskTree::DoneWith result) {
                                             m_niubashDownloadButton->setEnabled(true);
                                             // Pin the fresh download (empty field, or an older downloaded
                                             // release); a bash of one's own is left untouched.
                                             const Utils::FilePath bash = settings().bashPath();
                                             const bool isDownloadedNiubash = !bash.isEmpty()
                                                 && bash.isChildOf(
                                                    Core::ICore::userResourcePath("niubash"));
                                             if (result == QtTaskTree::DoneWith::Success
                                                 && (bash.isEmpty() || isDownloadedNiubash))
                                                 settings().bashPath.setValue(
                                                     Tools::Niubash::downloadedPath());
                                             showBash();
                                         });
            });

    auto *niubashGroup = Group{
        title(Tr::tr("bash (Windows)")),
        Column{
            m_niubashStatus,
            Row{settings().bashPath, m_niubashDownloadButton, bashResetButton},
        },
    }.emerge();

    // Project instructions (AGENTS.md / CLAUDE.md) appended to the chat
    // system message.
    m_loadInstructionsCheck = new QCheckBox(settings().loadProjectInstructions.displayName(), this);
    m_loadInstructionsCheck->setToolTip(settings().loadProjectInstructions.toolTip());
    m_loadInstructionsCheck->setChecked(settings().loadProjectInstructions());
    connect(m_loadInstructionsCheck,
            &QCheckBox::toggled,
            this,
            [](bool checked) { settings().loadProjectInstructions.setValue(checked); });

    // Runaway tool-loop guard: the maximum number of consecutive tool-only
    // turns (0 = no limit), mirroring the web UI's maxTurns cap.
    auto *maxToolTurnsLabel = new QLabel(settings().maxToolTurns.labelText(), this);
    m_maxToolTurnsSpin = new QSpinBox(this);
    m_maxToolTurnsSpin->setRange(0, 100000);
    m_maxToolTurnsSpin->setValue(settings().maxToolTurns());
    m_maxToolTurnsSpin->setToolTip(settings().maxToolTurns.toolTip());
    maxToolTurnsLabel->setBuddy(m_maxToolTurnsSpin);
    connect(m_maxToolTurnsSpin,
            QOverload<int>::of(&QSpinBox::valueChanged),
            this,
            [](int value) { settings().maxToolTurns.setValue(value); });
    auto *maxToolTurnsRow = new QWidget(this);
    auto *maxToolTurnsLayout = new QHBoxLayout(maxToolTurnsRow);
    maxToolTurnsLayout->setContentsMargins(0, 0, 0, 0);
    maxToolTurnsLayout->addWidget(maxToolTurnsLabel);
    maxToolTurnsLayout->addWidget(m_maxToolTurnsSpin);
    maxToolTurnsLayout->addStretch();

    // Collapsed tool-call preview: the number of result lines shown below
    // the one-line summary (the same count for every tool).
    auto *toolPreviewLinesLabel = new QLabel(settings().toolPreviewLines.labelText(), this);
    m_toolPreviewLinesSpin = new QSpinBox(this);
    m_toolPreviewLinesSpin->setRange(1, 100);
    m_toolPreviewLinesSpin->setValue(settings().toolPreviewLines());
    m_toolPreviewLinesSpin->setToolTip(settings().toolPreviewLines.toolTip());
    toolPreviewLinesLabel->setBuddy(m_toolPreviewLinesSpin);
    connect(m_toolPreviewLinesSpin,
            QOverload<int>::of(&QSpinBox::valueChanged),
            this,
            [](int value) { settings().toolPreviewLines.setValue(value); });
    auto *toolPreviewLinesRow = new QWidget(this);
    auto *toolPreviewLinesLayout = new QHBoxLayout(toolPreviewLinesRow);
    toolPreviewLinesLayout->setContentsMargins(0, 0, 0, 0);
    toolPreviewLinesLayout->addWidget(toolPreviewLinesLabel);
    toolPreviewLinesLayout->addWidget(m_toolPreviewLinesSpin);
    toolPreviewLinesLayout->addStretch();

    // MCP server management: the buttons act on the selected server group row
    // (every group except "Internal"; the builtin server cannot be edited or removed).
    m_addServerButton = new QPushButton(Tr::tr("Add..."), this);
    m_editServerButton = new QPushButton(Tr::tr("Edit"), this);
    m_removeServerButton = new QPushButton(Tr::tr("Remove"), this);
    m_editServerButton->setEnabled(false);
    m_removeServerButton->setEnabled(false);

    connect(m_addServerButton, &QPushButton::clicked, this, &ToolsSettingsWidget::addServer);
    connect(m_editServerButton, &QPushButton::clicked, this, &ToolsSettingsWidget::editServer);
    connect(m_removeServerButton,
            &QPushButton::clicked,
            this,
            &ToolsSettingsWidget::removeServer);

    // layout
    Column{
        Row{settings().workingDirectory, workdirBrowseButton, workdirResetButton},
        ripgrepGroup,
        If(HostOsInfo::isWindowsHost()) >> Then{niubashGroup},
        m_loadInstructionsCheck,
        maxToolTurnsRow,
        toolPreviewLinesRow,
        Row{
            Column{filterLineEdit, m_view},
            Column{m_addServerButton, m_editServerButton, m_removeServerButton, st},
        },
         m_detailEdit,
    }
        .attachTo(this);

    connect(filterLineEdit,
            &FancyLineEdit::textChanged,
            m_filterModel,
            &ToolsFilterModel::setFilterWildcard);

    // Filtering resets the expanded state of the group rows - re-expand them so
    // the matching tools are directly visible.
    connect(filterLineEdit, &FancyLineEdit::textChanged, this, [this] { m_view->expandAll(); });

    // keep model in sync when the user toggles a check-box
    connect(m_model, &TreeModel<>::dataChanged, this, [this](const QModelIndex &top) {
        if (m_synchronizing)
            return;
        m_synchronizing = true;

        // If a group row was toggled, propagate the state to its children.
        if (m_model->rowCount(top) > 0) {
            const Qt::CheckState groupState =
                    static_cast<Qt::CheckState>(m_model->data(top, Qt::CheckStateRole).toInt());
            if (groupState != Qt::PartiallyChecked) {
                const int childCount = m_model->rowCount(top);
                for (int row = 0; row < childCount; ++row)
                    m_model->setData(m_model->index(row, 0, top), groupState, Qt::CheckStateRole);
            }
        }

        syncGroupStates();

        m_synchronizing = false;
        updateEnabledToolsFromModel();
    });

    // The tools served by the MCP servers change at runtime (a server
    // connects / disconnects) - refresh the tree on that.
    connect(&McpBridge::instance(),
            &McpBridge::toolsChanged,
            this,
            [this] {
                fillModel();
                updateModelFromEnabledTools();
            });

    // The connection state of the servers changes at runtime (a server
    // starts or stops) - refresh the tree's status on that.
    connect(&McpBridge::instance(), &McpBridge::connectionChanged, this, &ToolsSettingsWidget::fillModel);

    connect(m_view->selectionModel(),
            &QItemSelectionModel::currentChanged,
            this,
            &ToolsSettingsWidget::showToolDefinition);

    // Double-clicking a configurable server group edits it.
    connect(m_view, &QTreeView::doubleClicked, this, [this](const QModelIndex &) {
        if (!configurableServerOf(m_view->model(), m_view->currentIndex()).isEmpty())
            editServer();
    });
}

void ToolsSettingsWidget::fillModel()
{
    m_model->clear();

    auto appendTool = [this](Utils::TreeItem *group, const QString &toolName) {
        std::unique_ptr<Tool> tmp = ToolFactory::instance().create(toolName);
        const QString json = tmp ? tmp->toolDefinition() : QString();

        QString description;
        if (!json.isEmpty()) {
            QJsonParseError err;
            const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8(), &err);
            if (!doc.isNull() && doc.isObject()) {
                // Schema: {"type": "function", "function": {"description": "...", ...}}
                const QJsonObject functionObj = doc.object().value(QStringLiteral("function")).toObject();
                if (!functionObj.isEmpty())
                    description = functionObj.value(QStringLiteral("description")).toString();
            }
        }

        if (description.isEmpty())
            description = Tr::tr("No description");

        group->appendChild(new ToolItem(toolName, description, json));
    };

    QStringList internalTools;
    QMap<QString, QStringList> mcpToolsByServer;
    for (const QString &toolName : ToolFactory::instance().creatorsList()) {
        const QString server = McpBridge::instance().serverForTool(toolName);
        if (server.isEmpty())
            internalTools << toolName;
        else
            mcpToolsByServer[server] << toolName;
    }

    // "Internal" - the tools implemented by this plugin
    if (!internalTools.isEmpty()) {
        auto *internalGroup = new GroupItem(Tr::tr("Internal"));
        m_model->rootItem()->appendChild(internalGroup);
        for (const QString &toolName : internalTools)
            appendTool(internalGroup, toolName);
    }

    // One group per MCP server: the builtin server first, then the configured ones
    // in stored order; a dead server is still shown so it can be edited or removed.
    QHash<QString, bool> connectedByServer;
    for (const McpBridge::ServerStatus &status : McpBridge::instance().serverStatuses())
        connectedByServer.insert(status.name, status.connected);
    QSet<QString> addedServers;
    const auto appendServerGroup = [&](const QString &serverName, bool configurable) {
        if (addedServers.contains(serverName))
            return;
        addedServers.insert(serverName);
        auto *serverGroup = new GroupItem(serverName,
                                          serverName,
                                          connectedByServer.value(serverName),
                                          configurable);
        m_model->rootItem()->appendChild(serverGroup);
        if (const auto tools = mcpToolsByServer.constFind(serverName); tools != mcpToolsByServer.constEnd())
            for (const QString &toolName : tools.value())
                appendTool(serverGroup, toolName);
    };
    // The builtin server first (not part of the configured list, not
    // editable); shown only while available.
    if (connectedByServer.contains(McpBridge::builtInServerName()))
        appendServerGroup(McpBridge::builtInServerName(), /*configurable=*/false);
    for (const Tools::McpServerConfig &config :
             Tools::McpServerConfig::fromJson(settings().mcpServersJson()))
        appendServerGroup(config.name, /*configurable=*/true);

    // Initialise the check-states from the stored settings
    updateModelFromEnabledTools();
    m_view->expandAll();
}

void ToolsSettingsWidget::showToolDefinition(const QModelIndex &current,
                                             const QModelIndex & /*previous*/)
{
    // The Edit / Remove buttons only act on a configurable server group row.
    m_editServerButton->setEnabled(false);
    m_removeServerButton->setEnabled(false);

    if (!current.isValid()) {
        m_detailEdit->clear();
        return;
    }

    // A top-level row is a group row; the MCP server groups show the
    // server's connection details.
    if (!current.parent().isValid()) {
        const QString serverName = current.data(GroupItem::ServerNameRole).toString();
        if (serverName.isEmpty()) {
            m_detailEdit->clear(); // "Internal" - nothing to show
            return;
        }

        const bool configurable = current.data(GroupItem::ConfigurableRole).toBool();
        m_editServerButton->setEnabled(configurable);
        m_removeServerButton->setEnabled(configurable);

        QStringList parts;
        parts << Tr::tr("Name: %1").arg(serverName);

        const Tools::McpServerConfig *config = nullptr;
        const QVector<Tools::McpServerConfig> servers =
                Tools::McpServerConfig::fromJson(settings().mcpServersJson());
        for (const Tools::McpServerConfig &candidate : servers)
            if (candidate.name == serverName) {
                config = &candidate;
                break;
            }

        if (config) {
            parts << Tr::tr("Endpoint: %1").arg(config->endpointDescription());
            parts << Tr::tr("Timeout: %1 s").arg(config->timeoutMs / 1000);
            if (config->isStdio()) {
                parts << (config->sandbox.has_value()
                              ? Tr::tr("Sandbox: %1")
                                        .arg(*config->sandbox ? Tr::tr("on") : Tr::tr("off"))
                              : Tr::tr("Sandbox: follow the global setting"));
            } else {
                parts << Tr::tr("Headers: %1")
                              .arg(config->headers.isEmpty() ? Tr::tr("(none)")
                                                             : config->headers.join(", "));
            }
            // The last failure (plus the child's stderr tail for a stdio
            // server), when there is one.
            for (const McpBridge::ServerStatus &status :
                     McpBridge::instance().serverStatuses()) {
                if (status.name == serverName && !status.diagnostics.isEmpty()) {
                    parts << QString();
                    parts << Tr::tr("Last error: %1").arg(status.diagnostics);
                    break;
                }
            }
            parts << QString();
            parts << Tr::tr("The tools served by this server are listed below; check a "
                            "tool to enable it for the chat.");
        } else {
            // The builtin server (not part of the configured list).
            for (const McpBridge::ServerStatus &status : McpBridge::instance().serverStatuses())
                if (status.name == serverName && status.url.isValid())
                    parts << Tr::tr("URL: %1").arg(status.url.toString());
            parts << QString();
            parts << Tr::tr("The builtin Qt Creator MCP server, managed by Qt Creator "
                            "itself (Tools > MCP in the Qt Creator settings).");
        }

        m_detailEdit->setPlainText(parts.join(QLatin1Char('\n')));
        return;
    }

    const QString description = current.data(ToolItem::DescriptionRole).toString();
    const QString json = current.data(ToolItem::JsonRole).toString();

    QStringList parts;
    if (!description.isEmpty())
        parts << description;
    if (!json.isEmpty()) {
        if (!parts.isEmpty())
            parts << QString();
        parts << json;
    }
    m_detailEdit->setPlainText(parts.join(QLatin1Char('\n')));
}

// Recompute the check-state of every group row from its children.
void ToolsSettingsWidget::syncGroupStates()
{
    const int groupCount = m_model->rowCount();
    for (int row = 0; row < groupCount; ++row) {
        const QModelIndex groupIdx = m_model->index(row, 0);
        int checked = 0;
        int unchecked = 0;
        const int childCount = m_model->rowCount(groupIdx);
        for (int childRow = 0; childRow < childCount; ++childRow) {
            const Qt::CheckState state = static_cast<Qt::CheckState>(
                    m_model->data(m_model->index(childRow, 0, groupIdx), Qt::CheckStateRole).toInt());
            if (state == Qt::Checked)
                ++checked;
            else if (state == Qt::Unchecked)
                ++unchecked;
        }

        const Qt::CheckState state = checked == 0 ? Qt::Unchecked
                               : unchecked == 0 ? Qt::Checked
                                                : Qt::PartiallyChecked;
        m_model->setData(groupIdx, state, Qt::CheckStateRole);
    }
}

void ToolsSettingsWidget::updateEnabledToolsFromModel()
{
    // Walk through all tools and collect the names whose check-state is Checked.
    QStringList enabled;
    QStringList enabledMcp;
    const int groupCount = m_model->rowCount();
    for (int groupRow = 0; groupRow < groupCount; ++groupRow) {
        const QModelIndex groupIdx = m_model->index(groupRow, 0);
        const int childCount = m_model->rowCount(groupIdx);
        for (int row = 0; row < childCount; ++row) {
            const QModelIndex idx = m_model->index(row, 0, groupIdx);
            const QString name = idx.data(Qt::DisplayRole).toString();
            const bool checked
                    = static_cast<Qt::CheckState>(idx.data(Qt::CheckStateRole).toInt()) == Qt::Checked;

            if (McpBridge::instance().isMcpTool(name)) {
                // MCP tools are disabled by default - only the checked ones are
                // stored (in the enabled list).
                if (checked)
                    enabledMcp << name;
            } else if (checked) {
                enabled << name;
            }
        }
    }
    // Write back to the global settings object.
    settings().enabledToolsList.setValue(enabled);
    settings().enabledMcpToolsList.setValue(enabledMcp);
}

void ToolsSettingsWidget::updateModelFromEnabledTools()
{
    // effectiveEnabledTools(): tools added by a newer plugin version show
    // up checked, like isToolEnabled() resolves them at run time.
    const QStringList enabled = effectiveEnabledTools();
    const QStringList enabledMcp = settings().enabledMcpToolsList();
    const int groupCount = m_model->rowCount();
    for (int groupRow = 0; groupRow < groupCount; ++groupRow) {
        const QModelIndex groupIdx = m_model->index(groupRow, 0);
        const int childCount = m_model->rowCount(groupIdx);
        for (int row = 0; row < childCount; ++row) {
            const QModelIndex idx = m_model->index(row, 0, groupIdx);
            const QString name = idx.data(Qt::DisplayRole).toString();

            // Local tools are checked when enabled; MCP tools are only checked
            // when the user explicitly enabled them.
            const bool checked = McpBridge::instance().isMcpTool(name)
                                     ? enabledMcp.contains(name)
                                     : enabled.contains(name);
            m_model->setData(idx, checked ? Qt::Checked : Qt::Unchecked, Qt::CheckStateRole);
        }
    }
    syncGroupStates();
}

void ToolsSettingsWidget::apply()
{
    // Ensure the latest UI state is persisted.
    updateEnabledToolsFromModel();
    // The settings object already knows its value, we just need to write it to disk.
    settings().writeSettings(); // writes all changed aspects, including enabledTools
}

// A click on a check-box cell does not reliably change the current index (or emit
// clicked), so watch the viewport's mouse release to update the details on the first click.
bool ToolsSettingsWidget::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_view->viewport() && event->type() == QEvent::MouseButtonRelease) {
        const auto *mouseEvent = static_cast<QMouseEvent *>(event);
        if (mouseEvent->button() == Qt::LeftButton) {
            const QModelIndex index = m_view->indexAt(mouseEvent->position().toPoint());
            if (index.isValid())
                showToolDefinition(index, QModelIndex());
        }
        return false;
    }
    return Core::IOptionsPageWidget::eventFilter(watched, event);
}

void ToolsSettingsWidget::cancel()
{
    // Re-load the stored value - this discards any UI changes.
    settings().readSettings(); // reload from .ini
    m_loadInstructionsCheck->setChecked(settings().loadProjectInstructions());
    m_maxToolTurnsSpin->setValue(settings().maxToolTurns());
    m_toolPreviewLinesSpin->setValue(settings().toolPreviewLines());
    fillModel(); // also drop server groups that were added but not applied
    updateModelFromEnabledTools(); // reflect the stored state in the UI
}

/* ----------------------------------------------- MCP servers management */

QString ToolsSettingsWidget::configurableServerOf(const QAbstractItemModel *model,
                                                  const QModelIndex &index)
{
    if (!index.isValid() || index.parent().isValid())
        return {};
    if (index.data(GroupItem::ConfigurableRole).toBool())
        return index.data(GroupItem::ServerNameRole).toString();
    return {};
}

void ToolsSettingsWidget::addServer()
{
    McpServerDialog dialog(Tools::McpServerConfig{}, this);
    if (dialog.exec() != QDialog::Accepted)
        return;

    Tools::McpServerConfig server = dialog.server();

    // The builtin server's name is reserved.
    if (server.name == McpBridge::builtInServerName()) {
        QMessageBox::warning(this,
                             Tr::tr("MCP Server"),
                             Tr::tr("The name \"%1\" is reserved for the builtin Qt "
                                    "Creator MCP server.")
                                     .arg(McpBridge::builtInServerName()));
        return;
    }

    QVector<Tools::McpServerConfig> servers =
            Tools::McpServerConfig::fromJson(settings().mcpServersJson());

    // Adding a name that is already configured replaces that entry.
    int replaceAt = -1;
    for (int i = 0; i < servers.size(); ++i)
        if (servers[i].name == server.name) {
            replaceAt = i;
            break;
        }
    if (replaceAt >= 0)
        servers[replaceAt] = server;
    else
        servers.append(server);

    settings().mcpServersJson.setValue(Tools::McpServerConfig::toJson(servers));
    fillModel();
    selectServerRow(server.name);
}

void ToolsSettingsWidget::editServer()
{
    const QString name =
            configurableServerOf(m_view->model(), m_view->currentIndex());
    if (name.isEmpty())
        return;

    Tools::McpServerConfig server;
    for (const Tools::McpServerConfig &candidate :
             Tools::McpServerConfig::fromJson(settings().mcpServersJson()))
        if (candidate.name == name) {
            server = candidate;
            break;
        }

    McpServerDialog dialog(server, this);
    if (dialog.exec() != QDialog::Accepted)
        return;

    Tools::McpServerConfig edited = dialog.server();

    // The builtin server's name is reserved.
    if (edited.name == McpBridge::builtInServerName()) {
        QMessageBox::warning(this,
                             Tr::tr("MCP Server"),
                             Tr::tr("The name \"%1\" is reserved for the builtin Qt "
                                    "Creator MCP server.")
                                     .arg(McpBridge::builtInServerName()));
        return;
    }

    // Replaced by the (old) row name - editing may also rename the server.
    QVector<Tools::McpServerConfig> updated =
            Tools::McpServerConfig::fromJson(settings().mcpServersJson());
    for (int i = 0; i < updated.size(); ++i)
        if (updated[i].name == name) {
            updated[i] = edited;
            break;
        }

    settings().mcpServersJson.setValue(Tools::McpServerConfig::toJson(updated));
    fillModel();
    selectServerRow(edited.name);
}

void ToolsSettingsWidget::removeServer()
{
    const QString name =
            configurableServerOf(m_view->model(), m_view->currentIndex());
    if (name.isEmpty())
        return;

    QVector<Tools::McpServerConfig> servers =
            Tools::McpServerConfig::fromJson(settings().mcpServersJson());
    servers.erase(std::remove_if(servers.begin(),
                                 servers.end(),
                                 [&name](const Tools::McpServerConfig &s) { return s.name == name; }),
                  servers.end());
    settings().mcpServersJson.setValue(Tools::McpServerConfig::toJson(servers));
    fillModel();
}

void ToolsSettingsWidget::selectServerRow(const QString &serverName)
{
    const QAbstractItemModel *model = m_view->model();
    for (int row = 0; row < model->rowCount(); ++row) {
        const QModelIndex index = model->index(row, 0);
        if (index.data(GroupItem::ServerNameRole).toString() == serverName) {
            m_view->setCurrentIndex(index);
            return;
        }
    }
}

/* ---------------------------------------------------------------- GroupItem */

ToolsSettingsWidget::GroupItem::GroupItem(const QString &groupName,
                                          const QString &serverName,
                                          bool connected,
                                          bool configurable)
    : m_name(groupName)
    , m_serverName(serverName)
    , m_connected(connected)
    , m_configurable(configurable)
{
}

QVariant ToolsSettingsWidget::GroupItem::data(int column, int role) const
{
    if (column == 0) {
        if (role == Qt::DisplayRole)
            return m_name;
        if (role == Qt::CheckStateRole)
            return m_checkState;
        return QVariant();
    }

    if (column == 1 && role == Qt::DisplayRole) {
        if (!m_serverName.isEmpty() && !m_connected)
            return Tr::tr("not connected");
        const int count = childCount();
        if (count == 0)
            return m_serverName.isEmpty() ? QVariant()
                                          : Tr::tr("no tools");
        return count == 1 ? QStringLiteral("1 tool")
                          : QString::number(count) + QStringLiteral(" tools");
    }

    if (role == ServerNameRole)
        return m_serverName;
    if (role == ConfigurableRole)
        return m_configurable;

    return QVariant();
}

Qt::ItemFlags ToolsSettingsWidget::GroupItem::flags(int column) const
{
    if (column == 0)
        return Qt::ItemIsEnabled | Qt::ItemIsUserCheckable | Qt::ItemIsSelectable;
    return Qt::ItemIsEnabled | Qt::ItemIsSelectable;
}

/* The actual propagation to the children is done by the widget's
 * dataChanged handler - here we only track the requested state. */
bool ToolsSettingsWidget::GroupItem::setData(int column, const QVariant &value, int role)
{
    if (column == 0 && role == Qt::CheckStateRole) {
        const Qt::CheckState newState = static_cast<Qt::CheckState>(value.toInt());
        if (newState != m_checkState) {
            m_checkState = newState;
            // Returning true tells TreeModel<> to emit dataChanged for us.
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------ ToolsFilterModel */

ToolsSettingsWidget::ToolsFilterModel::ToolsFilterModel(QObject *parent)
    : QSortFilterProxyModel(parent)
{
    // All columns are checked; the actual matching is done in
    // filterAcceptsRow() (name, full description and group name are all
    // taken into account there).
    setFilterKeyColumn(-1);
    setFilterCaseSensitivity(Qt::CaseInsensitive);
}

bool ToolsSettingsWidget::ToolsFilterModel::filterAcceptsRow(int source_row,
                                                             const QModelIndex &source_parent) const
{
    const QRegularExpression regex = filterRegularExpression();
    const QModelIndex index = sourceModel()->index(source_row, 0, source_parent);

    if (sourceModel()->hasChildren(index)) {
        // Group row: visible when the group name matches or when at least one
        // of the children does.
        if (regex.match(sourceModel()->data(index, Qt::DisplayRole).toString()).hasMatch())
            return true;
        const int childCount = sourceModel()->rowCount(index);
        for (int row = 0; row < childCount; ++row)
            if (filterAcceptsRow(row, index))
                return true;
        return false;
    }

    // Tool row: match against the name, the full (unelided) description or
    // the name of the group the tool belongs to.
    if (regex.match(sourceModel()->data(index, Qt::DisplayRole).toString()).hasMatch())
        return true;
    QString description = sourceModel()->data(index, ToolItem::DescriptionRole).toString();
    if (description.isEmpty())
        description = sourceModel()->data(index.siblingAtColumn(1), Qt::DisplayRole).toString();
    if (regex.match(description).hasMatch())
        return true;
    if (source_parent.isValid()
        && regex.match(sourceModel()->data(source_parent, Qt::DisplayRole).toString()).hasMatch())
        return true;
    return false;
}

/* --------------------------------------------------------------- ToolItem */

ToolsSettingsWidget::ToolItem::ToolItem(const QString &toolName,
                                        const QString &description,
                                        const QString &json)
    : m_name(toolName)
    , m_description(description)
    , m_json(json)
{
    // default to unchecked - the UI will later set the correct state
    m_checkState = Qt::Unchecked;
}

QVariant ToolsSettingsWidget::ToolItem::data(int column, int role) const
{
    // Column 0 - name + check-box
    if (column == 0) {
        if (role == Qt::DisplayRole)
            return m_name;
        if (role == Qt::CheckStateRole)
            return m_checkState;
        if (role == Qt::ToolTipRole)
            return elideForList(m_description);
        return QVariant();
    }

    // Column 1 - description (elided, the full text is in the detail pane)
    if (column == 1 && role == Qt::DisplayRole)
        return elideForList(m_description);

    if (role == Qt::ToolTipRole)
        return elideForList(m_description);
    if (role == DescriptionRole)
        return m_description;
    if (role == JsonRole)
        return m_json;

    return QVariant();
}

/* flags() - only column 0 is user-checkable */
Qt::ItemFlags ToolsSettingsWidget::ToolItem::flags(int column) const
{
    if (column == 0)
        return Qt::ItemIsEnabled | Qt::ItemIsUserCheckable | Qt::ItemIsSelectable;
    return Qt::ItemIsEnabled | Qt::ItemIsSelectable;
}

/* setData() - handle changes of the check-state */
bool ToolsSettingsWidget::ToolItem::setData(int column, const QVariant &value, int role)
{
    Q_UNUSED(column);
    if (role == Qt::CheckStateRole) {
        const Qt::CheckState newState = static_cast<Qt::CheckState>(value.toInt());
        if (newState != m_checkState) {
            m_checkState = newState;
            // Returning true tells TreeModel<> to emit dataChanged for us.
            return true;
        }
    }
    return false;
}

/* ------------------------------------------ ToolsJsonHighlighter */

ToolsJsonHighlighter::ToolsJsonHighlighter(QTextDocument *document)
    : QSyntaxHighlighter(document)
{
    m_engine.setDefinition(syntaxDefinitionForName(QStringLiteral("JSON")));
    m_defaultFormat =
            TextEditor::globalFontSettings().data().toTextCharFormat(TextEditor::C_TEXT);
}

void ToolsJsonHighlighter::highlightBlock(const QString &text)
{
    // The engine carries inter-line state (e.g. an unterminated string).
    // Reset it at the start of the document so re-highlighting fresh
    // content does not continue a state from the previous content.
    if (currentBlock().blockNumber() == 0)
        m_engine.resetState();

    QVector<HighlightFragment> fragments;
    m_engine.highlight(text, m_defaultFormat, fragments);
    int position = 0;
    for (const HighlightFragment &fragment : fragments) {
        setFormat(position, fragment.text.length(), fragment.format);
        position += fragment.text.length();
    }
}

/* ----------------------------------------------------------- McpServerDialog */

McpServerDialog::McpServerDialog(const Tools::McpServerConfig &server, QWidget *parent)
    : QDialog(parent)
{
    setWindowTitle(Tr::tr("MCP Server"));

    m_nameEdit = new QLineEdit(server.name, this);
    m_nameEdit->setPlaceholderText(Tr::tr("Display name, e.g. My MCP server"));

    m_transportCombo = new QComboBox(this);
    m_transportCombo->addItem(Tr::tr("Streamable HTTP (remote server)"));
    m_transportCombo->addItem(Tr::tr("stdio (local command)"));

    // streamable-HTTP fields
    m_urlEdit = new QLineEdit(server.url.toString(), this);
    m_urlEdit->setPlaceholderText(Tr::tr("https://host:port/mcp"));

    m_headersEdit = new QPlainTextEdit(this);
    m_headersEdit->setPlainText(server.headers.join(QLatin1Char('\n')));
    m_headersEdit->setPlaceholderText(Tr::tr("One \"Name: value\" header per line, e.g.\n"
                                             "Authorization: Bearer <token>"));
    m_headersEdit->setMaximumHeight(80);

    using namespace Layouting;
    m_httpFields = new QWidget(this);
    Form httpForm;
    httpForm.addRow({new QLabel(Tr::tr("URL:")), m_urlEdit});
    httpForm.addRow({new QLabel(Tr::tr("Headers:")), m_headersEdit});
    httpForm.attachTo(m_httpFields);

    // stdio fields
    m_commandEdit = new QLineEdit(server.command, this);
    m_commandEdit->setPlaceholderText(Tr::tr("Command, e.g. npx, uvx, python3, /path/to/server"));

    m_argsEdit = new QPlainTextEdit(this);
    m_argsEdit->setPlainText(server.args.join(QLatin1Char('\n')));
    m_argsEdit->setPlaceholderText(Tr::tr("One argument per line, e.g.\n"
                                          "-y\n@modelcontextprotocol/server-filesystem"));
    m_argsEdit->setMaximumHeight(80);

    QStringList envLines;
    for (auto it = server.env.constBegin(); it != server.env.constEnd(); ++it)
        envLines << it.key() + QLatin1Char('=') + it.value();
    m_envEdit = new QPlainTextEdit(this);
    m_envEdit->setPlainText(envLines.join(QLatin1Char('\n')));
    m_envEdit->setPlaceholderText(Tr::tr("Environment overrides, one NAME=value per line"));
    m_envEdit->setMaximumHeight(80);

    m_cwdEdit = new QLineEdit(server.cwd, this);
    m_cwdEdit->setPlaceholderText(Tr::tr("Working directory, \"~\" is expanded (empty: the tools' working directory)"));

    m_timeoutSpin = new QSpinBox(this);
    // Wide enough for any realistic timeout; a stored timeoutMs that is not a
    // multiple of 1000 is rounded when the dialog is applied.
    m_timeoutSpin->setRange(1, std::numeric_limits<int>::max() / 1000);
    m_timeoutSpin->setSuffix(Tr::tr(" s"));
    m_timeoutSpin->setValue(qMax(1, server.timeoutMs / 1000));
    m_timeoutSpin->setToolTip(Tr::tr("Per-tool-call timeout"));

    m_sandboxCheck = new QCheckBox(Tr::tr("Run in sandbox"), this);
    m_sandboxCheck->setTristate(true);
    m_sandboxCheck->setToolTip(Tr::tr("Confine the server process like the sandboxed bash "
                                      "tool (working directory and temp writable, credential "
                                      "locations unreadable, no network unless the Sandbox "
                                      "settings lift it). Half-checked: follow the global "
                                      "'Sandbox commands' setting."));
    if (!server.sandbox.has_value())
        m_sandboxCheck->setCheckState(Qt::PartiallyChecked);
    else
        m_sandboxCheck->setCheckState(*server.sandbox ? Qt::Checked : Qt::Unchecked);

    m_stdioFields = new QWidget(this);
    Form stdioForm;
    stdioForm.addRow({new QLabel(Tr::tr("Command:")), m_commandEdit});
    stdioForm.addRow({new QLabel(Tr::tr("Arguments:")), m_argsEdit});
    stdioForm.addRow({new QLabel(Tr::tr("Environment:")), m_envEdit});
    stdioForm.addRow({new QLabel(Tr::tr("Directory:")), m_cwdEdit});
    stdioForm.addRow({new QLabel(), m_sandboxCheck});
    stdioForm.attachTo(m_stdioFields);

    m_buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    connect(m_buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(m_buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

    // A Form initializer list is flushed as a *single* row (first item =
    // label, the rest in an HBox), so each field gets its own addRow().
    Form form;
    form.addRow({new QLabel(Tr::tr("Name:")), m_nameEdit});
    form.addRow({new QLabel(Tr::tr("Transport:")), m_transportCombo});
    form.addRow({m_httpFields});
    form.addRow({m_stdioFields});
    // The per-call timeout applies to both transports.
    form.addRow({new QLabel(Tr::tr("Timeout:")), m_timeoutSpin});

    Column{form, m_buttons}.attachTo(this);

    // Preselect the transport the stored config uses.
    m_transportCombo->setCurrentIndex(server.isStdio() ? 1 : 0);

    connect(m_nameEdit, &QLineEdit::textChanged, this, &McpServerDialog::updateValidation);
    connect(m_urlEdit, &QLineEdit::textChanged, this, &McpServerDialog::updateValidation);
    connect(m_commandEdit, &QLineEdit::textChanged, this, &McpServerDialog::updateValidation);
    connect(m_transportCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this] { updateTransportVisibility(); updateValidation(); });
    updateTransportVisibility();
    updateValidation();
}

void McpServerDialog::updateTransportVisibility()
{
    const bool stdio = m_transportCombo->currentIndex() == 1;
    m_httpFields->setVisible(!stdio);
    m_stdioFields->setVisible(stdio);
}

Tools::McpServerConfig McpServerDialog::server() const
{
    Tools::McpServerConfig config;
    config.name = m_nameEdit->text().trimmed();
    if (m_transportCombo->currentIndex() == 1) {
        config.command = m_commandEdit->text().trimmed();
        // One argument per line; args are positional, so empty lines in the
        // middle are kept (only trailing ones - a stray Enter - are dropped).
        QStringList args = m_argsEdit->toPlainText().split(QLatin1Char('\n'));
        while (!args.isEmpty() && args.last().trimmed().isEmpty())
            args.removeLast();
        for (const QString &line : args)
            config.args << line.trimmed();
        const QStringList envLines =
                m_envEdit->toPlainText().split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        for (const QString &line : envLines) {
            const int equals = line.indexOf(QLatin1Char('='));
            if (equals <= 0)
                continue;
            config.env.insert(line.left(equals).trimmed(), line.mid(equals + 1));
        }
        config.cwd = m_cwdEdit->text().trimmed();
        switch (m_sandboxCheck->checkState()) {
        case Qt::Checked:
            config.sandbox = true;
            break;
        case Qt::Unchecked:
            config.sandbox = false;
            break;
        case Qt::PartiallyChecked:
            config.sandbox = std::nullopt;
            break;
        }
    } else {
        config.url = QUrl(m_urlEdit->text().trimmed());
        const QStringList lines =
                m_headersEdit->toPlainText().split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        for (const QString &line : lines)
            if (!line.trimmed().isEmpty())
                config.headers << line.trimmed();
    }
    config.timeoutMs = m_timeoutSpin->value() * 1000;
    return config;
}

void McpServerDialog::updateValidation()
{
    m_buttons->button(QDialogButtonBox::Ok)->setEnabled(server().isValid());
}

} // namespace LlamaCpp
