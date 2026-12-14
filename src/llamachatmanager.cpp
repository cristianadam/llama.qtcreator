#include <QCoreApplication>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLoggingCategory>
#include <QNetworkReply>
#include <QProcess>
#include <QTimer>

#include <algorithm>
#include <optional>

#include <coreplugin/documentmanager.h>
#include <coreplugin/editormanager/editormanager.h>
#include <coreplugin/textdocument.h>

#include <projectexplorer/project.h>
#include <projectexplorer/projectmanager.h>

#include "llamachatmanager.h"
#include "llamaconstants.h"
#include "llamaserver.h"
#include "llamasettings.h"
#include "projectinstructions.h"
#include "skills.h"
#include "llamastorage.h"
#include "markdownrenderer.h"
#include "llamathinkingsectionparser.h"
#include "llamatr.h"
#include "tools/factory.h"
#include "tools/mcpbridge.h"
#include "tools/tool.h"
#include "tools/tool_utils.h"
#include "tools/websearch_tool.h"

#include <utils/filepath.h>

Q_LOGGING_CATEGORY(llamaChatNetwork, "llama.cpp.chat.network", QtWarningMsg)
Q_LOGGING_CATEGORY(llamaChatTools, "llama.cpp.chat.tools", QtWarningMsg)

using namespace ProjectExplorer;
using namespace Utils;

namespace LlamaCpp {

// Whether the chat template references the kwarg in a {{ ... }} or {% ... %} block.
static bool chatTemplateHasKwarg(const QString &tmpl, const QString &kwarg)
{
    if (tmpl.isEmpty())
        return false;
    const QRegularExpression re(
        QStringLiteral("(\\{\\{[^{}]*\\b%1\\b[^{}]*\\}\\}|\\{%[^{}]*\\b%1\\b[^{}]*%\\})")
            .arg(QRegularExpression::escape(kwarg)),
        QRegularExpression::CaseInsensitiveOption);
    return re.match(tmpl).hasMatch();
}

// The first thinking-control kwarg the template exposes ("enable_thinking", "reasoning_effort"
// or "thinking"); empty when it exposes none. A template may expose more than one - see
// chatTemplateHasKwarg().
static QString chatTemplateThinkingKwarg(const QString &tmpl)
{
    static const QStringList kwargs{QLatin1String("enable_thinking"),
                                    QLatin1String("reasoning_effort"),
                                    QLatin1String("thinking")};
    for (const QString &kwarg : std::as_const(kwargs)) {
        if (chatTemplateHasKwarg(tmpl, kwarg))
            return kwarg;
    }
    return QString();
}

// The token budget of a budget-mode thinking level (the web UI's
// REASONING_EFFORT_TOKENS); -1 for "max" (unlimited) and for levels that
// are not budget levels.
static int thinkingLevelBudgetTokens(const QString &level)
{
    if (level == QLatin1String("low"))
        return 512;
    if (level == QLatin1String("medium"))
        return 2048;
    if (level == QLatin1String("high"))
        return 8192;
    return -1;
}

static void addCommonPayloadParams(QJsonObject &payload, const QString &model)
{
    payload["samplers"] = settings().samplers.value();
    payload["temperature"] = settings().temperature.value();
    payload["dynatemp_range"] = settings().dynatemp_range.value();
    payload["dynatemp_exponent"] = settings().dynatemp_exponent.value();
    payload["top_k"] = settings().top_k.value();
    payload["top_p"] = settings().top_p.value();
    payload["min_p"] = settings().min_p.value();
    payload["typical_p"] = settings().typical_p.value();
    payload["xtc_probability"] = settings().xtc_probability.value();
    payload["xtc_threshold"] = settings().xtc_threshold.value();
    payload["repeat_last_n"] = settings().repeat_last_n.value();
    payload["repeat_penalty"] = settings().repeat_penalty.value();
    payload["presence_penalty"] = settings().presence_penalty.value();
    payload["frequency_penalty"] = settings().frequency_penalty.value();
    payload["dry_multiplier"] = settings().dry_multiplier.value();
    payload["dry_base"] = settings().dry_base.value();
    payload["dry_allowed_length"] = settings().dry_allowed_length.value();
    // Newer llama.cpp servers reject negative values; the -1 default
    // ("fall back to repeat_last_n") is what the server assumes when the
    // field is omitted.
    if (settings().dry_penalty_last_n.value() >= 0)
        payload["dry_penalty_last_n"] = settings().dry_penalty_last_n.value();
    payload["max_tokens"] = settings().max_tokens.value();
    // Progress and timings are always requested so the context-usage and
    // speed labels in the status bar can be populated.
    payload["timings_per_token"] = true;
    payload["return_progress"] = true;
    // Thinking level, the same payload as the llama.cpp web UI (see
    // ChatManager::addThinkingPayloadParams()).
    ChatManager::addThinkingPayloadParams(
        payload, ChatManager::instance().serverProps(),
        settings().thinkingLevel.value());
    // Select the active model; required by router-mode servers, ignored by
    // single-model ones.
    if (!model.isEmpty())
        payload["model"] = model;
}

// Auxiliary requests (title, follow-up suggestions) run with fixed cheap settings - a hard
// max_tokens cap and thinking disabled - so they do not delay the user's next prompt.
void ChatManager::addAuxiliaryPayloadParams(QJsonObject &payload, int maxTokens,
                                            bool useChatModel) const
{
    payload["max_tokens"] = maxTokens;
    payload["temperature"] = 0.2;
    payload["top_p"] = 0.9;
    addAuxiliaryThinkingParams(payload, serverProps().chat_template);

    // An optional dedicated (typically smaller) model for these tasks, cf.
    // the "task model" in Open WebUI. Empty falls back to the chat model.
    const QString model = useChatModel
            ? m_selectedModel
            : (settings().utilityModel.value().isEmpty() ? m_selectedModel
                                                         : settings().utilityModel.value());
    if (!model.isEmpty())
        payload["model"] = model;
}

// Local tools are enabled when listed in EnabledToolsList. Tools served by
// MCP servers are disabled by default and only included when the user
// explicitly enabled them (EnabledMcpToolsList).
static bool isToolEnabled(const QString &toolName)
{
    if (McpBridge::instance().isMcpTool(toolName))
        return settings().enabledMcpToolsList().contains(toolName);
    // effectiveEnabledTools() also enables tools that were registered after
    // the user's stored list was written (new plugin version).
    return effectiveEnabledTools().contains(toolName);
}

static void addToolsToPayload(QJsonObject &payload, const QStringList *allowedTools = nullptr)
{
    QJsonArray toolsArr;
    const QStringList creatorsList = ToolFactory::instance().creatorsList();
    for (const QString &toolName : std::as_const(creatorsList)) {
        std::unique_ptr<Tool> tool = ToolFactory::instance().create(toolName);
        if (!tool)
            continue; // e.g. a remote tool that disappeared mid-flight

        QJsonParseError err;
        QJsonDocument doc = QJsonDocument::fromJson(tool->toolDefinition().toUtf8(), &err);
        if (err.error != QJsonParseError::NoError || !doc.isObject()) {
            qWarning() << "Invalid tool JSON:" << err.errorString();
            continue;
        }

        const QJsonObject functionObj = doc.object().value(QStringLiteral("function")).toObject();
        const QString name = functionObj.value(QStringLiteral("name")).toString();

        if (allowedTools && !allowedTools->contains(name)) {
            // Not part of the conversation-specific tool whitelist (task
            // sub-agent) - it must not be advertised either.  An empty
            // whitelist means no tools at all.
            continue;
        }

        if (!isToolEnabled(name)) {
            // Skip disabled tools - they must never be advertised to the server.
            qCInfo(llamaChatTools).nospace()
                << "Tool '" << name << "' is disabled, not adding it to payload.";
            continue;
        }

        if (name == QLatin1String("skill") && Skills::enabledSkills().isEmpty()) {
            // No skills to load - advertising the tool would only cost
            // context. It reappears as soon as a skill is enabled.
            continue;
        }
        if (name == QLatin1String("websearch")
                && !Tools::WebSearchConfig::fromSettings().isConfigured()) {
            // No search backend configured - every call would fail.
            continue;
        }

        QJsonObject root;
        root[QStringLiteral("type")] = QStringLiteral("function");
        root[QStringLiteral("function")] = functionObj;
        toolsArr.append(root);
    }

    if (!toolsArr.isEmpty())
        payload["tools"] = toolsArr;
}

ChatManager &ChatManager::instance()
{
    static ChatManager inst;
    return inst;
}

ChatManager::ChatManager(QObject *parent)
    : QObject(parent)
    , m_storage(&Storage::instance())
{
    initServerProps();
    refreshModels();

    // Reconnect the model status feed 1 s after it breaks (the web UI's
    // SSE_RECONNECT_MS); the reconnect itself re-reads the configured
    // endpoint, so an endpoint change while the server is down is picked up.
    m_modelSseReconnectTimer.setSingleShot(true);
    connect(&m_modelSseReconnectTimer, &QTimer::timeout, this, [this]() {
        if (m_modelSseWanted && !m_modelSseReply)
            openModelSseFeed();
    });

    // Servers without the /models/sse feed give no signal that they
    // (re)started with a different model; probe their identity periodically
    // (see checkServerIdentity()).
    m_serverCheckTimer.setInterval(10000);
    connect(&m_serverCheckTimer, &QTimer::timeout, this, [this]() {
        if (m_modelSseWanted && m_modelSseReply)
            return; // the live feed already keeps the state current
        if (m_identityCheckReply)
            return; // a probe is still in flight (e.g. a slow timeout)
        checkServerIdentity();
    });
    m_serverCheckTimer.start();

    // A newly configured FIM/utility/loop-judge model must be loaded on the router.
    settings().modelFim.addOnChanged(this, [this] { ensureConfiguredModelsLoaded(); });
    settings().utilityModel.addOnChanged(this, [this] { ensureConfiguredModelsLoaded(); });
    settings().loopJudgeModel.addOnChanged(this, [this] { ensureConfiguredModelsLoaded(); });
    settings().lastSelectedModel.addOnChanged(
        this, [this] { selectModel(settings().lastSelectedModel.value()); });

    connect(m_storage, &Storage::messageAppended, this, &ChatManager::messageAppended);
    connect(m_storage, &Storage::conversationCreated, [this](const QString &convId) {
        if (!m_taskConvCreationPending && !m_taskConversations.contains(convId))
            m_activeConvId = convId;
        emit conversationCreated(convId);
    });
    connect(m_storage, &Storage::conversationRenamed, this, &ChatManager::conversationRenamed);
    connect(m_storage, &Storage::conversationDeleted, this, &ChatManager::conversationDeleted);
    connect(m_storage, &Storage::messageExtraUpdated, this, &ChatManager::messageExtraUpdated);

    // "Human Editor" documents: saving the split text editor commits its
    // content as a chat message (a new assistant reply, or the in-place
    // edit of a stored message).
    connect(Core::EditorManager::instance(),
            &Core::EditorManager::aboutToSave,
            this,
            [this](Core::IDocument *document, Core::IDocument::SaveOption) {
                auto it = m_humanEditorSessions.find(document);
                if (it == m_humanEditorSessions.end())
                    return;
                // A pending reply is committed at most once (a later save is a
                // plain file save); an in-place edit re-updates the message on
                // every save.
                if (it->committed && it->msgId <= 0)
                    return;
                it->committed = true;

                Core::BaseTextDocument *textDocument =
                    qobject_cast<Core::BaseTextDocument *>(document);
                const QString content = textDocument ? textDocument->plainText() : QString();

                if (it->msgId > 0)
                    updateMessageContent(it->convId, it->msgId, content);
                else
                    commitHumanEditorMessage(it->convId, content);

                // Note: the throw-away file is removed when the editor closes
                // (not here - the actual file write happens after this signal).
            });

    // Closing a "Human Editor" editor without saving aborts the pending
    // reply (an in-place edit simply keeps the old content).
    connect(Core::EditorManager::instance(),
            &Core::EditorManager::editorAboutToClose,
            this,
            [this](Core::IEditor *editor) {
                for (auto it = m_humanEditorSessions.begin();
                     it != m_humanEditorSessions.end();
                     ++it) {
                    if (it->editor != editor)
                        continue;
                    // A pending reply that was never saved is discarded; an
                    // in-place edit that was never saved keeps the old text.
                    if (it->msgId <= 0 && !it->committed)
                        abortHumanEditorMessage(it->convId);
                    if (!it->filePath.isEmpty())
                        QFile::remove(it->filePath);
                    m_humanEditorSessions.erase(it);
                    return;
                }
            });
}

static QNetworkReply *getServerProps(QNetworkAccessManager *manager,
                                     const QString &baseUrl,
                                     const QString &apiKey,
                                     const QString &model = {})
{
    // In router mode the server-level answer is a dummy; the model's
    // details come from /props?model=<id>, proxied to its child server.
    QUrl url(baseUrl + "/props"
             + (model.isEmpty() ? QString()
                                : QStringLiteral("?model=")
                                      + QUrl::toPercentEncoding(model)));
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    if (!apiKey.isEmpty())
        req.setRawHeader("Authorization", ("Bearer " + apiKey).toUtf8());

    return manager->get(req);
}

static LlamaCppServerProps parseServerProps(const QByteArray &json)
{
    LlamaCppServerProps props;
    const QJsonObject obj = QJsonDocument::fromJson(json).object();
    props.build_info = obj.value("build_info").toString();
    props.model_path = obj.value("model_path").toString();
    props.model_ftype = obj.value("model_ftype").toString();
    props.total_slots = obj.value("total_slots").toInt();
    QJsonObject genSettings = obj.value("default_generation_settings").toObject();
    props.n_ctx = genSettings.value("n_ctx").toInt();
    QJsonObject mod = obj.value("modalities").toObject();
    props.modalities.vision = mod.value("vision").toBool();
    props.modalities.audio = mod.value("audio").toBool();
    props.chat_template = obj.value("chat_template").toString();
    props.chat_template_tool_use = obj.value("chat_template_tool_use").toString();
    const QJsonObject caps = obj.value("chat_template_caps").toObject();
    const QJsonArray effortLevels = caps.value("reasoning_effort_levels").toArray();
    for (const QJsonValue &value : effortLevels)
        props.reasoningEffortLevels << value.toString();
    props.bos_token = obj.value("bos_token").toString();
    props.eos_token = obj.value("eos_token").toString();
    props.role = obj.value("role").toString();
    return props;
}

void ChatManager::refreshServerProps()
{
    initServerProps();
}

void ChatManager::checkServerIdentity()
{
    QNetworkReply *reply = getServerProps(&m_network,
                                          settings().chatEndpoint.value(),
                                          settings().chatApiKey.value());
    m_identityCheckReply = reply;
    QObject::connect(reply, &QNetworkReply::finished, [this, reply]() {
        m_identityCheckReply = nullptr;
        if (reply->error() != QNetworkReply::NoError) {
            // The server is down (restarting?): the next successful probe
            // picks up the new state.
            reply->deleteLater();
            return;
        }
        const QJsonObject obj = QJsonDocument::fromJson(reply->readAll()).object();
        reply->deleteLater();

        const QString role = obj.value("role").toString();
        const QString modelPath = obj.value("model_path").toString();
        const QString buildInfo = obj.value("build_info").toString();
        const int nCtx = obj.value("default_generation_settings")
                             .toObject()
                             .value("n_ctx")
                             .toInt();
        if (role == m_serverProps.role && modelPath == m_serverProps.model_path
            && buildInfo == m_serverProps.build_info && nCtx == m_serverProps.n_ctx)
            return; // unchanged

        // The server (re)started with a different model or configuration:
        // refresh the props and the model list (the latter re-selects a
        // valid model and updates the combo and the welcome screen).
        initServerProps();
        refreshModels();
    });
}

void ChatManager::initServerProps()
{
    QNetworkReply *reply = getServerProps(&m_network,
                                          settings().chatEndpoint.value(),
                                          settings().chatApiKey.value());
    QObject::connect(reply, &QNetworkReply::finished, [reply, this]() {
        if (reply->error() != QNetworkReply::NoError) {
            qCWarning(llamaChatNetwork) << "Failed to fetch server props:" << reply->errorString();
            reply->deleteLater();
            return;
        }
        m_serverProps = parseServerProps(reply->readAll());
        // The cached model details and any in-flight fetch are for the
        // previous server; drop both.
        if (QNetworkReply *modelReply = m_modelPropsReply) {
            m_modelPropsReply = nullptr;
            modelReply->abort();
            modelReply->deleteLater();
        }
        m_modelProps = LlamaCppServerProps();
        m_modelPropsId.clear();
        reply->deleteLater();

        // The /models/sse feed only exists in router mode; keep it in sync
        // with the server's role and the (possibly changed) endpoint.
        const QString endpoint = settings().chatEndpoint.value();
        if (m_serverProps.role == QLatin1String("router")) {
            if (!m_modelSseWanted || m_modelSseEndpoint != endpoint) {
                closeModelSseFeed();
                openModelSseFeed();
            }
        } else {
            closeModelSseFeed();
        }

        // The role is known now: the model list may have arrived before this
        // answer (startup, endpoint change), in which case its
        // refreshModelProps() call could not fetch the details yet.
        refreshModelProps();

        emit serverPropsUpdated();
    });
}

// Heuristics mirroring the llama.cpp web UI's chat-template thinking detector:
// look for thinking-control Jinja variables, thinking conditionals and paired
// thinking tag markers in the model's chat template.
static bool chatTemplateSupportsThinking(const QString &tmpl)
{
    if (tmpl.isEmpty())
        return false;

    static const QStringList kwargVars{QLatin1String("enable_thinking"),
                                       QLatin1String("reasoning_effort"),
                                       QLatin1String("thinking_budget")};
    for (const QString &kwarg : std::as_const(kwargVars)) {
        const QRegularExpression re(
            QStringLiteral("(\\{\\{[^{}]*\\b%1\\b[^{}]*\\}\\}|\\{%[^{}]*\\b%1\\b[^{}]*%\\})")
                .arg(QRegularExpression::escape(kwarg)),
            QRegularExpression::CaseInsensitiveOption);
        if (re.match(tmpl).hasMatch())
            return true;
    }

    static const QRegularExpression conditionals[] = {
        QRegularExpression(QStringLiteral("\\{%-?\\s*if\\s+\\(?\\s*\\w*enable[\\s_]+\\w*(thinking|think|reasoning)"),
                           QRegularExpression::CaseInsensitiveOption),
        QRegularExpression(QStringLiteral("\\{%-?\\s*if\\s+\\w*(thinking|reasoning)\\s*(is not|==|!=)"),
                           QRegularExpression::CaseInsensitiveOption),
        QRegularExpression(QStringLiteral("\\{%-?\\s*if\\s+not\\s+\\w*enable"),
                           QRegularExpression::CaseInsensitiveOption),
        QRegularExpression(QStringLiteral("\\{%-?\\s*if\\s+ns\\.enable_thinking"),
                           QRegularExpression::CaseInsensitiveOption),
    };
    for (const auto &re : conditionals) {
        if (re.match(tmpl).hasMatch())
            return true;
    }

    struct TagPair
    {
        QString start;
        std::optional<QString> end; // self-closing tag when unset
    };
    static const TagPair tagPatterns[] = {
        {QLatin1String("<think"), QStringLiteral("</think")},
        {QLatin1String("<|channel>thought"), QStringLiteral("<|channel|>")},
        {QLatin1String("<|think|>"), std::nullopt},
        {QLatin1String("<seed:think|>"), std::nullopt},
    };
    for (const auto &pair : tagPatterns) {
        if (tmpl.contains(pair.start)
            && (!pair.end.has_value() || tmpl.contains(*pair.end)))
            return true;
    }

    return false;
}

bool ChatManager::serverSupportsThinking() const
{
    return chatTemplateSupportsThinking(serverProps().chat_template);
}

void ChatManager::addAuxiliaryThinkingParams(QJsonObject &payload,
                                             const QString &chatTemplate)
{
    // Disable thinking the way the template understands it: boolean kwargs go into
    // chat_template_kwargs, "reasoning_effort" templates take the OAI field with "none".
    const QString thinkingKwarg = chatTemplateThinkingKwarg(chatTemplate);
    QJsonObject kwargs;
    // "reasoning_effort" is not a boolean kwarg - the OAI field below covers it.
    if (!thinkingKwarg.isEmpty() && thinkingKwarg != QLatin1String("reasoning_effort"))
        kwargs.insert(thinkingKwarg, false);
    // Also turn off reasoning_effort when the template exposes it (Qwen4 exposes both):
    // a server default (presets.ini) would otherwise survive the request merge.
    if (chatTemplateHasKwarg(chatTemplate, QStringLiteral("reasoning_effort")))
        payload["reasoning_effort"] = QStringLiteral("none");
    if (!kwargs.isEmpty())
        payload["chat_template_kwargs"] = kwargs;
}

QStringList ChatManager::thinkingMenuLevels(const QStringList &templateLevels,
                                            bool supportsThinking)
{
    // The web UI's menu: "default" and "off", plus the levels the chat
    // template honours (filtered to the known ones), or the token-budget
    // levels when it honours none.
    const QStringList levels{QStringLiteral("default"), QStringLiteral("off")};
    static const QStringList knownLevels{QLatin1String("minimal"),
                                         QLatin1String("low"),
                                         QLatin1String("medium"),
                                         QLatin1String("high"),
                                         QLatin1String("xhigh"),
                                         QLatin1String("max")};
    QStringList modelLevels;
    for (const QString &level : templateLevels) {
        if (knownLevels.contains(level))
            modelLevels << level;
    }
    if (!modelLevels.isEmpty())
        return levels + modelLevels;
    if (supportsThinking)
        return levels
               + QStringList{QLatin1String("low"), QLatin1String("medium"),
                             QLatin1String("high"), QLatin1String("max")};
    return levels;
}

QString ChatManager::resolveThinkingLevel(const QStringList &menuLevels,
                                          const QString &storedLevel)
{
    return menuLevels.contains(storedLevel) ? storedLevel
                                            : QStringLiteral("default");
}

void ChatManager::addThinkingPayloadParams(QJsonObject &payload,
                                           const LlamaCppServerProps &props,
                                           const QString &storedLevel)
{
    // Explicit levels override the server default: template-honoured levels go as the OAI
    // "reasoning_effort" field, the rest as a token budget; "default" omits everything.
    const QString thinkingLevel =
        resolveThinkingLevel(thinkingMenuLevels(props.reasoningEffortLevels,
                                                chatTemplateSupportsThinking(
                                                    props.chat_template)),
                             storedLevel);
    if (thinkingLevel == QLatin1String("default"))
        return;
    const bool on = thinkingLevel != QLatin1String("off");
    const QString thinkingKwarg = chatTemplateThinkingKwarg(props.chat_template);
    if (thinkingKwarg != QLatin1String("reasoning_effort"))
        payload["chat_template_kwargs"] = QJsonObject(
            {{thinkingKwarg.isEmpty() ? QStringLiteral("enable_thinking")
                                      : thinkingKwarg,
             on}});
    else if (!on)
        payload["reasoning_effort"] = QStringLiteral("none");
    if (props.reasoningEffortLevels.contains(thinkingLevel))
        payload["reasoning_effort"] = thinkingLevel;
    else if (const int budget = thinkingLevelBudgetTokens(thinkingLevel);
             budget >= 0)
        payload["thinking_budget_tokens"] = budget;
}

QStringList ChatManager::thinkingLevels() const
{
    return thinkingMenuLevels(serverProps().reasoningEffortLevels,
                              serverSupportsThinking());
}

QString ChatManager::resolvedThinkingLevel() const
{
    return resolveThinkingLevel(thinkingLevels(), settings().thinkingLevel.value());
}

QList<ChatManager::ModelEntry> ChatManager::models() const
{
    return m_models;
}

QString ChatManager::selectedModel() const
{
    return m_selectedModel;
}

void ChatManager::refreshModels()
{
    QUrl url(settings().chatEndpoint.value() + "/models");
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    if (!settings().chatApiKey.value().isEmpty())
        req.setRawHeader("Authorization", ("Bearer " + settings().chatApiKey.value()).toUtf8());

    QNetworkReply *reply = m_network.get(req);
    connect(reply, &QNetworkReply::finished, [this, reply]() {
        if (reply->error() == QNetworkReply::NoError) {
            const QJsonArray arr = QJsonDocument::fromJson(reply->readAll())
                                       .object()
                                       .value("data")
                                       .toArray();
            QList<ModelEntry> entries;
            for (const auto &v : arr) {
                const QJsonObject obj = v.toObject();
                const ModelEntry entry{obj.value("id").toString(),
                                       obj.value("status").toObject().value("value").toString()};
                if (!entry.id.isEmpty())
                    entries.append(entry);
            }
            m_models = entries;
            if (!m_models.isEmpty()) {
                bool selected = false;
                for (const auto &m : std::as_const(m_models))
                    if (m.id == m_selectedModel)
                        selected = true;
                if (selected) {
                    // The list contains the selection: the just-picked
                    // guard is done, the restore paths apply again.
                    m_noModelChosen = false;
                } else if (!isHumanEditor() && !m_noModelChosen) {
                    // The selection vanished (a restart, a removed model): resume with the remembered
                    // one when still offered; m_noModelChosen guards a just-picked model.
                    const QString remembered = settings().lastSelectedModel.value();
                    bool restored = false;
                    for (const auto &m : std::as_const(m_models)) {
                        if (m.id != remembered)
                            continue;
                        m_selectedModel = m.id;
                        restored = true;
                        requestModelLoad(m.id);
                        break;
                    }
                    if (!restored) {
                        // Fall back to the loaded model; when none is loaded, select nothing - the
                        // first list entry may be unloaded, and "Human Editor" is not in the list.
                        m_selectedModel.clear();
                        for (const auto &m : std::as_const(m_models))
                            if (m.status == QLatin1String("loaded")) {
                                m_selectedModel = m.id;
                                break;
                            }
                    }
                }
            }
            // The server (re)started: load the configured models (FIM,
            // utility) that the fresh server does not have loaded yet.
            if (m_ensureConfiguredModels) {
                m_ensureConfiguredModels = false;
                ensureConfiguredModelsLoaded();
            }
            // The selected model's details (router mode) follow the list:
            // a load finished while polling, or the auto-selection changed.
            refreshModelProps();
        } else {
            qCWarning(llamaChatNetwork) << "Failed to fetch model list:" << reply->errorString();
        }
        reply->deleteLater();

        emit modelsUpdated();
        updateModelPolling();
    });
}

void ChatManager::refreshModelProps()
{
    // Router-mode /props is a dummy; the model's details come from /props?model=<id>, which
    // answers only while that model is loaded.
    const bool router = m_serverProps.role == QLatin1String("router");
    QString loadedModel;
    if (router) {
        for (const auto &m : std::as_const(m_models))
            if (m.id == m_selectedModel
                && (m.status == QLatin1String("loaded") || m.status == QLatin1String("sleeping")))
                loadedModel = m.id;
    }
    if (loadedModel.isEmpty()) {
        if (QNetworkReply *reply = m_modelPropsReply) {
            // Clear the pointer first so the finished handler the abort
            // triggers cannot touch stale state.
            m_modelPropsReply = nullptr;
            reply->abort();
            reply->deleteLater();
        }
        if (!m_modelPropsId.isEmpty()) {
            m_modelPropsId.clear();
            m_modelProps = LlamaCppServerProps();
            emit serverPropsUpdated();
        }
        return;
    }
    if (loadedModel == m_modelPropsId)
        return; // already cached
    QNetworkReply *reply = getServerProps(&m_network,
                                          settings().chatEndpoint.value(),
                                          settings().chatApiKey.value(),
                                          loadedModel);
    if (QNetworkReply *superseded = m_modelPropsReply) {
        m_modelPropsReply = reply; // the old handler bails on the mismatch
        superseded->abort();
        superseded->deleteLater();
    } else {
        m_modelPropsReply = reply;
    }
    connect(reply, &QNetworkReply::finished, this, [this, reply, loadedModel]() {
        if (m_modelPropsReply != reply)
            return; // superseded by a newer request
        m_modelPropsReply = nullptr;
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            // The model unloaded (or the server restarted) meanwhile; the
            // next list update re-fetches.
            qCWarning(llamaChatNetwork) << "Failed to fetch model props:" << reply->errorString();
            return;
        }
        m_modelProps = parseServerProps(reply->readAll());
        m_modelPropsId = loadedModel;
        emit serverPropsUpdated();
    });
}

void ChatManager::requestModelLoad(const QString &id)
{
    for (const auto &m : std::as_const(m_models)) {
        if (m.id != id || m.status.isEmpty()
            || m.status == QLatin1String("loaded") || m.status == QLatin1String("loading"))
            continue;
        QUrl url(settings().chatEndpoint.value() + "/models/load");
        QNetworkRequest req(url);
        req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
        if (!settings().chatApiKey.value().isEmpty())
            req.setRawHeader("Authorization", ("Bearer " + settings().chatApiKey.value()).toUtf8());
        QJsonObject body;
        body["model"] = id;
        QNetworkReply *reply = m_network.post(req, QJsonDocument(body).toJson());
        connect(reply, &QNetworkReply::finished, [reply]() {
            if (reply->error() != QNetworkReply::NoError)
                qCWarning(llamaChatNetwork) << "Failed to load model:" << reply->errorString();
            reply->deleteLater();
        });
        break;
    }
}

// The chat's model combo and the Models menu are outside the options
// dialog, so the selection they make is persisted right away, like the
// menu toggles do (the settings page persists it through its own apply).
static void persistSettings()
{
    settings().apply();
    settings().writeSettings();
}

bool ChatManager::fimEndpointIsChatServer()
{
    const QUrl fim = QUrl(settings().endpoint.value());
    const QUrl chat = QUrl(settings().chatEndpoint.value());
    return fim.isValid() && chat.isValid()
           && fim.host() == chat.host() && fim.port() == chat.port();
}

bool ChatManager::isConfiguredModel(const QString &id) const
{
    if (id == settings().utilityModel.value())
        return true;
    if (id == settings().loopJudgeModel.value())
        return true;
    return id == settings().modelFim.value() && fimEndpointIsChatServer();
}

void ChatManager::ensureConfiguredModelsLoaded()
{
    if (!settings().utilityModel.value().isEmpty())
        requestModelLoad(settings().utilityModel.value());
    if (!settings().loopJudgeModel.value().isEmpty())
        requestModelLoad(settings().loopJudgeModel.value());
    if (!settings().modelFim.value().isEmpty())
        requestModelLoad(settings().modelFim.value());
}

void ChatManager::requestModelUnload(const QString &id)
{
    QUrl url(settings().chatEndpoint.value() + "/models/unload");
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    if (!settings().chatApiKey.value().isEmpty())
        req.setRawHeader("Authorization", ("Bearer " + settings().chatApiKey.value()).toUtf8());
    QJsonObject body;
    body["model"] = id;
    QNetworkReply *reply = m_network.post(req, QJsonDocument(body).toJson());
    connect(reply, &QNetworkReply::finished, [reply]() {
        if (reply->error() != QNetworkReply::NoError)
            qCWarning(llamaChatNetwork) << "Failed to unload model:" << reply->errorString();
        reply->deleteLater();
    });
}

void ChatManager::selectModel(const QString &id)
{
    if (id == m_selectedModel)
        return;
    const QString previous = m_selectedModel;
    m_selectedModel = id;
    // The selection (an explicit "no model", or a picked model) must
    // survive the refreshModels() fallback until a list confirms it.
    m_noModelChosen = true;

    // Unload the previous model when the selection moves on; a model
    // still used as the FIM or utility model stays loaded.
    for (const auto &m : std::as_const(m_models)) {
        if (m.id != previous || m.status != QLatin1String("loaded"))
            continue;
        if (!isConfiguredModel(previous))
            requestModelUnload(previous);
        break;
    }

    if (id.isEmpty()) {
        // No model active: forget the remembered selection, so a
        // restart does not load it again.
        settings().lastSelectedModel.setValue(QString());
        persistSettings();
        refreshModelProps();
        emit modelsUpdated();
        updateModelPolling();
        return;
    }

    // Remember the selection so a restart resumes with this model; the
    // "Human Editor" endpoint is not a server model and is not remembered.
    if (!isHumanEditor()) {
        settings().lastSelectedModel.setValue(id);
        persistSettings();
    }

    // The "Human Editor" endpoint is not a server model: no load request.
    if (isHumanEditor()) {
        refreshModelProps(); // drops the details of the last real model
        emit modelsUpdated();
        return;
    }

    requestModelLoad(id);

    // The new selection's details: fetched now when the model is already
    // loaded, by the list polling once the load finishes.
    refreshModelProps();
    emit modelsUpdated();
    updateModelPolling();
}

void ChatManager::updateModelPolling()
{
    bool anyLoading = false;
    for (const auto &m : std::as_const(m_models))
        if (m.status == QLatin1String("loading")) {
            anyLoading = true;
            break;
        }

    if (anyLoading && !m_modelPollTimer) {
        m_modelPollTimer = new QTimer(this);
        m_modelPollTimer->setInterval(1000);
        connect(m_modelPollTimer, &QTimer::timeout, this, [this]() { refreshModels(); });
    }
    if (m_modelPollTimer) {
        if (anyLoading && !m_modelPollTimer->isActive())
            m_modelPollTimer->start();
        else if (!anyLoading && m_modelPollTimer->isActive())
            m_modelPollTimer->stop();
    }
}

void ChatManager::openModelSseFeed()
{
    if (m_modelSseReply)
        return; // already connected or connecting

    m_modelSseWanted = true;
    m_modelSseEndpoint = settings().chatEndpoint.value();
    m_modelSseBuffer.clear();

    QUrl url(m_modelSseEndpoint + "/models/sse");
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    if (!settings().chatApiKey.value().isEmpty())
        req.setRawHeader("Authorization", ("Bearer " + settings().chatApiKey.value()).toUtf8());

    QNetworkReply *reply = m_network.get(req);
    m_modelSseReply = reply;
    m_modelSseConnected = false;

    // The server sends no keep-alive: reconnected response headers mean the server (re)started,
    // so the cached model list and props are stale.
    QObject::connect(reply, &QNetworkReply::metaDataChanged, this, [this, reply]() {
        if (m_modelSseReply != reply)
            return; // superseded by a feed for a new endpoint
        if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200)
            return;
        m_modelSseConnected = true;
        // The server (re)started: the configured models must be loaded again; the load requests
        // need the model list, so defer to the next list update when it has not arrived yet.
        if (m_modelSseRefreshOnReconnect) {
            m_modelSseRefreshOnReconnect = false;
            m_ensureConfiguredModels = true;
            refreshModels();
            initServerProps();
        } else if (m_models.isEmpty()) {
            m_ensureConfiguredModels = true;
        } else {
            ensureConfiguredModelsLoaded();
        }
    });
    QObject::connect(reply, &QNetworkReply::readyRead, this, [this, reply]() {
        if (m_modelSseReply != reply)
            return;
        handleModelSseData(reply->readAll());
    });
    QObject::connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        if (m_modelSseReply != reply)
            return; // closeModelSseFeed() already took over
        m_modelSseReply = nullptr;
        const bool wasConnected = m_modelSseConnected;
        m_modelSseConnected = false;
        m_modelSseBuffer.clear();
        reply->deleteLater();
        if (!m_modelSseWanted)
            return;
        const int httpStatus =
            reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (httpStatus >= 400 && httpStatus < 500) {
            // The server refuses the stream (an older llama-server without
            // /models/sse, a bad API key): retrying will not help.
            m_modelSseWanted = false;
            m_modelSseEndpoint.clear();
            return;
        }
        // The stream broke: the server stopped (restart, crash) or the
        // connection dropped.  Reconnect after a short delay; the model list
        // and props are refreshed once the new connection is up.
        if (wasConnected)
            m_modelSseRefreshOnReconnect = true;
        m_modelSseReconnectTimer.start(1000);
    });
}

void ChatManager::closeModelSseFeed()
{
    m_modelSseWanted = false;
    m_modelSseEndpoint.clear();
    m_modelSseRefreshOnReconnect = false;
    m_modelSseReconnectTimer.stop();
    if (QNetworkReply *reply = m_modelSseReply) {
        // Clear the pointer first so the finished handler the abort triggers
        // cannot schedule a reconnect.
        m_modelSseReply = nullptr;
        reply->abort();
        reply->deleteLater();
    }
}

void ChatManager::handleModelSseData(const QByteArray &chunk)
{
    m_modelSseBuffer += chunk;
    int sep;
    while ((sep = m_modelSseBuffer.indexOf("\n\n")) >= 0) {
        // Decode the record whole (not the chunks) so a multi-byte UTF-8
        // character split across two reads cannot corrupt the JSON.
        const QString record = QString::fromUtf8(m_modelSseBuffer.left(sep));
        m_modelSseBuffer.remove(0, sep + 2);
        // One record is "data: <json>" (the server sends a single data line
        // per event); ignore comments and the other SSE fields.
        QString payload;
        for (const QString &line : record.split(QLatin1Char('\n'))) {
            if (!line.startsWith(QLatin1String("data:")))
                continue;
            if (!payload.isEmpty())
                payload += QLatin1Char('\n');
            payload += line.mid(5).trimmed();
        }
        if (payload.isEmpty())
            continue;
        const QJsonObject envelope = QJsonDocument::fromJson(payload.toUtf8()).object();
        if (envelope.contains("event"))
            applyModelSseEvent(envelope);
    }
}

void ChatManager::applyModelSseEvent(const QJsonObject &envelope)
{
    const QString event = envelope.value("event").toString();
    if (event == QLatin1String("models_reload") || event == QLatin1String("model_remove")
        || event == QLatin1String("download_finished") || event == QLatin1String("download_failed")) {
        // The router's model table changed (a reload, a removed model, a
        // finished download): the cached list is stale, refetch it.
        refreshModels();
        return;
    }
    if (event == QLatin1String("download_progress")) {
        // A download the server runs for a load: relay the byte progress so
        // the UI can show it; only for the selected model, the one waited for.
        const QString model = envelope.value("model").toString();
        const QString selected = m_selectedModel;
        if (!selected.isEmpty() && sameModelId(model, selected)) {
            qint64 done = 0;
            qint64 total = 0;
            downloadProgressTotals(envelope.value("data").toObject(), &done, &total);
            emit modelDownloadProgress(selected, done, total);
        }
        return;
    }
    if (event == QLatin1String("status_change") || event == QLatin1String("model_status")
        || event == QLatin1String("status_update")) {
        // The web UI's live status update: apply it to the matching model
        // instead of waiting for the next /models poll.
        const QString model = envelope.value("model").toString();
        const QJsonObject data = envelope.value("data").toObject();
        const QString status = data.value("status").toString();
        // While loading, the payload carries {stages, current, value}: relay
        // it for the selected model so the UI can show the load progress.
        // An event without a value carries no progress and is ignored.
        const QJsonObject progress = data.value("progress").toObject();
        const QJsonValue progressValue = progress.value("value");
        const QString selected = m_selectedModel;
        if (!selected.isEmpty() && sameModelId(model, selected) && progressValue.isDouble()) {
            QStringList stages;
            for (const QJsonValue &v : progress.value("stages").toArray())
                stages << v.toString();
            emit modelLoadProgress(selected, stages, progress.value("current").toString(),
                                   progressValue.toDouble());
        }
        // Prefer an exact id match; only fall back to the loose match when
        // the list has no exact entry, so a bare-id event hits one model.
        int match = -1;
        for (int i = 0; i < m_models.size(); ++i) {
            if (m_models.at(i).id == model) {
                match = i;
                break;
            }
        }
        if (match < 0) {
            for (int i = 0; i < m_models.size(); ++i) {
                if (sameModelId(m_models.at(i).id, model)) {
                    match = i;
                    break;
                }
            }
        }
        bool changed = false;
        if (match >= 0 && m_models.at(match).status != status) {
            m_models[match].status = status;
            changed = true;
        }
        if (changed) {
            updateModelPolling();
            refreshModelProps(); // the selected model loaded or unloaded
            emit modelsUpdated();
        }
    }
}

bool ChatManager::isGenerating(const QString &convId) const
{
    return m_pendingMessages.contains(convId) || m_runningTools.value(convId) > 0;
}

qint64 ChatManager::pendingTurnStart(const QString &convId) const
{
    return m_pendingMessages.contains(convId) ? m_pendingMessages[convId].timestamp : 0;
}

ViewingChat ChatManager::getViewingChat(const QString &convId) const
{
    ViewingChat vc{m_storage->getOneConversation(convId), m_storage->getMessages(convId)};
    return vc;
}

// Renders a tool call and its result as a collapsible Markdown block,
// mirroring the tool bubble shown in the chat UI.  Returns an empty
// string when the message carries no tool call.
static QString toolCallToMarkdown(const Message &msg)
{
    const ToolCallInfo call = toolCallInfoForMessage(msg.extra);
    const QString functionName = call.name;
    const QString argumentsJson = call.argumentsJson;
    QString functionResult;
    QString toolStatus;

    for (const QVariantMap &e : msg.extra) {
        if (e.contains("tool_result"))
            functionResult = toolResultText(e.value("tool_result").toJsonObject().value("content"));
        if (e.contains("tool_status"))
            toolStatus = e.value("tool_status").toString(); // "success" / "failed"
        // NB: tool_calls, tool_result and tool_status may live in the same
        // extra entry, so these must be independent checks.
    }

    if (functionName.isEmpty())
        return {};

    QJsonObject args;
    QString formattedArgs = argumentsJson;
    const QJsonDocument argDoc = QJsonDocument::fromJson(argumentsJson.toUtf8());
    if (argDoc.isObject()) {
        args = argDoc.object();
        formattedArgs = QString::fromUtf8(QJsonDocument(args).toJson(QJsonDocument::Indented));
    }

    // Reuse the tool's one-line summary so the export matches what the UI
    // shows in the collapsed tool bubble.
    QString summary = QStringLiteral("Tool: %1").arg(functionName);
    if (const std::unique_ptr<Tool> tool = ToolFactory::instance().create(functionName))
        summary = tool->oneLineSummary(args);
    if (!toolStatus.isEmpty())
        summary += QStringLiteral(" (%1)").arg(toolStatus);

    if (functionResult.endsWith('\n'))
        functionResult.chop(1);

    QString md = QStringLiteral("<details>\n<summary>%1</summary>\n").arg(summary);
    md += QStringLiteral("\n**Arguments**\n\n```json\n") + formattedArgs + QStringLiteral("\n```\n");
    if (!functionResult.isEmpty())
        md += QStringLiteral("\n**Result**\n\n```\n") + functionResult + QStringLiteral("\n```\n");
    md += QStringLiteral("\n</details>\n\n");

    return md;
}

QString ChatManager::messageToMarkdown(const Message &msg)
{
    if (msg.role == "tool")
        return toolCallToMarkdown(msg);

    // Embed the persisted diagram SVGs so the export shows the rendered
    // pictures instead of re-computing them (or losing them in viewers
    // without mermaid/KaTeX support).
    const QMap<QString, MarkdownRenderer::DiagramSvg> diagrams
        = MarkdownRenderer::diagramSvgsFromExtra(msg.extra);

    if (msg.role == "user")
        return QStringLiteral("### User\n\n")
               + MarkdownRenderer::embedDiagramSvgs(msg.content, diagrams)
               + QStringLiteral("\n\n");

    // Assistant (or anything else).
    QString processedContent = msg.content;
    processedContent.replace(ThinkingSectionParser::startToken(),
                             "<details><summary>Thought</summary>\n");
    processedContent.replace(ThinkingSectionParser::endToken(),
                             "\n</details>\n\n");

    // A tool-call-only assistant message renders through its tool bubble,
    // whose call + result are exported with the tool message instead.
    if (processedContent.trimmed().isEmpty()) {
        for (const QVariantMap &e : msg.extra) {
            if (e.contains("tool_calls"))
                return {};
        }
    }

    return QStringLiteral("### Assistant\n\n")
           + MarkdownRenderer::embedDiagramSvgs(processedContent, diagrams)
           + QStringLiteral("\n\n");
}

void ChatManager::saveDiagramSvg(const Message &msg, const QVariantMap &entry)
{
    if (msg.id < 0 || msg.convId.isEmpty())
        return;

    if (auto it = m_pendingMessages.find(msg.convId);
        it != m_pendingMessages.end() && it->id == msg.id) {
        // Still streaming: stash the entry in the pending message, it is
        // committed to the database with the message.
        for (QVariantMap &e : it->extra) {
            if (e.value("key").toString() == entry.value("key").toString()) {
                e = entry;
                return;
            }
        }
        it->extra << entry;
        return;
    }

    // Already committed: merge the entry into the stored extra (a theme or
    // font change re-renders the diagram and updates the entry in place).
    for (const Message &stored : m_storage->getMessages(msg.convId)) {
        if (stored.id != msg.id)
            continue;
        QList<QVariantMap> extra = stored.extra;
        bool found = false;
        for (QVariantMap &e : extra) {
            if (e.value("key").toString() == entry.value("key").toString()) {
                e = entry;
                found = true;
            }
        }
        if (!found)
            extra << entry;
        m_storage->updateMessageExtra(stored, extra);
        return;
    }
}

QVector<Message> ChatManager::displayMessagesForLeaf(const QVector<Message> &messages,
                                                     qint64 leafNodeId,
                                                     bool includeRoot)
{
    const QVector<Message> leafPath
        = Storage::filterByLeafNodeId(messages, leafNodeId, includeRoot);

    QMap<qint64, const Message *> byId;
    for (const Message &m : messages)
        byId.insert(m.id, &m);

    QVector<Message> res;
    QSet<qint64> emitted;
    for (const Message &msg : leafPath) {
        if (emitted.contains(msg.id))
            continue;

        QVector<const Message *> toolChildren;
        QHash<QString, const Message *> byCallId;
        for (qint64 cid : msg.children) {
            auto it = byId.constFind(cid);
            if (it == byId.constEnd() || it.value()->role != "tool")
                continue;
            toolChildren.append(it.value());
            const QString callId = toolCallInfoForMessage(it.value()->extra).id;
            if (!callId.isEmpty())
                byCallId.insert(callId, it.value());
        }

        if (toolChildren.isEmpty()) {
            res.append(msg);
            emitted.insert(msg.id);
            continue;
        }

        // The batch in the assistant's tool_calls order, not completion order.
        std::stable_sort(toolChildren.begin(), toolChildren.end(),
                         [](const Message *a, const Message *b) {
                             return a->timestamp < b->timestamp;
                         });
        QVector<const Message *> ordered;
        QSet<const Message *> referenced;
        for (const QVariantMap &e : msg.extra) {
            if (!e.contains("tool_calls"))
                continue;
            for (const QJsonValue &v : e.value("tool_calls").toJsonArray()) {
                const QString id = v.toObject().value("id").toString();
                auto cit = byCallId.constFind(id);
                if (cit == byCallId.constEnd())
                    continue;
                ordered.append(cit.value());
                referenced.insert(cit.value());
                byCallId.erase(cit);
            }
        }
        for (const Message *m : toolChildren)
            if (!referenced.contains(m))
                ordered.append(m);

        res.append(msg);
        emitted.insert(msg.id);
        for (const Message *m : ordered) {
            if (emitted.contains(m->id))
                continue;
            res.append(*m);
            emitted.insert(m->id);
        }
    }
    return res;
}

void ChatManager::sendMessage(const QString &convId,
                              qint64 leafNodeId,
                              const QString &content,
                              const QList<QVariantMap> &extra,
                              std::function<void(qint64)> onChunk)
{
    if (content.trimmed().isEmpty() || convId.isEmpty())
        return;

    // A user message breaks any tool-call streak (runaway guard).
    m_consecutiveToolTurns.remove(convId);
    m_toolCallLoopDetectors.remove(convId);
    cancelLoopJudge(convId);

    // Mid-run steering: the message is queued and handed to the model at the next loop point,
    // and persisted there - the in-flight assistant message is not committed yet.
    if (isGenerating(convId)) {
        m_steeringQueue[convId].append(SteeringMessage{content, extra});
        emit steeringQueueChanged(convId, m_steeringQueue.value(convId).size());
        onChunk(leafNodeId);
        return;
    }

    // Drain messages queued during an earlier turn first: they were sent
    // before this one and must precede it in the branch.
    const qint64 parent = flushSteeringQueue(convId, leafNodeId);

    Message newMsg;
    auto now = QDateTime::currentMSecsSinceEpoch();
    newMsg.convId = convId;
    newMsg.type = "text";
    newMsg.timestamp = now;
    newMsg.role = "user";
    newMsg.content = content;
    newMsg.parent = parent;
    newMsg.children.clear();
    newMsg.extra = extra; // simple wrapper - see MessageExtra

    m_storage->appendMsg(newMsg, parent);
    onChunk(newMsg.id);

    // generate assistant reply
    generateMessage(newMsg.convId, newMsg.id, onChunk);
}

int ChatManager::steeringQueueSize(const QString &convId) const
{
    return m_steeringQueue.value(convId).size();
}

QStringList ChatManager::steeringQueue(const QString &convId) const
{
    QStringList res;
    for (const SteeringMessage &sm : m_steeringQueue.value(convId))
        res << sm.content;
    return res;
}

void ChatManager::removeSteeringMessage(const QString &convId, int index)
{
    auto it = m_steeringQueue.find(convId);
    if (it == m_steeringQueue.end() || index < 0 || index >= it->size())
        return;
    it->removeAt(index);
    if (it->isEmpty())
        m_steeringQueue.erase(it);
    emit steeringQueueChanged(convId, m_steeringQueue.value(convId).size());
}

qint64 ChatManager::flushSteeringQueue(const QString &convId, qint64 afterId)
{
    auto it = m_steeringQueue.find(convId);
    if (it == m_steeringQueue.end() || it->isEmpty())
        return afterId;

    qint64 parent = afterId;
    for (const SteeringMessage &sm : std::as_const(*it)) {
        Message msg;
        msg.convId = convId;
        msg.type = "text";
        msg.timestamp = QDateTime::currentMSecsSinceEpoch();
        msg.role = "user";
        msg.content = sm.content;
        msg.parent = parent;
        msg.children.clear();
        msg.extra = sm.extra;

        m_storage->appendMsg(msg, parent);
        parent = msg.id;
    }

    m_steeringQueue.erase(it);
    emit steeringQueueChanged(convId, 0);
    return parent;
}

// Context overflow: the history no longer fits the window. "context" alone is too broad
// ("context canceled" is a transport error), so it must come with a size-related word.
static bool isContextOverflowError(const QString &msg)
{
    const QString lower = msg.toLower();
    if (lower.contains(QLatin1String("overflow")))
        return true;
    if (!lower.contains(QLatin1String("context")))
        return false;
    if (lower.contains(QLatin1String("cancel")) || lower.contains(QLatin1String("deadline")))
        return false;
    return lower.contains(QLatin1String("exceed"))
            || lower.contains(QLatin1String("fit"))
            || lower.contains(QLatin1String("smaller"))
            || lower.contains(QLatin1String("length"))
            || lower.contains(QLatin1String("window"))
            || lower.contains(QLatin1String("n_ctx"))
            || lower.contains(QLatin1String("tokens"));
}

// The error message of a JSON error object: {"error": {"message": ...}},
// {"error": "..."} or a bare {"message": ...}.
static QString errorMessageFromJson(const QJsonObject &obj)
{
    const QJsonValue err = obj.value(QStringLiteral("error"));
    if (err.isString())
        return err.toString();
    const QJsonObject errObj = err.isObject() ? err.toObject() : obj;
    QString msg = errObj.value(QStringLiteral("message")).toString();
    if (msg.isEmpty())
        msg = errObj.value(QStringLiteral("type")).toString();
    return msg;
}

static bool parseJsonObject(const QByteArray &text, QJsonObject *obj)
{
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(text, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return false;
    *obj = doc.object();
    return true;
}

// Dispatches one complete SSE event (the text between two blank lines): "data:" lines form
// the payload, errors become {"error"} chunks, and a payload that does not parse is skipped.
static void dispatchSSEEvent(const QByteArray &event,
                             const std::function<void(const QJsonObject &)> &onChunk,
                             const std::function<void(const QString &)> &onError)
{
    QByteArray data;
    QByteArray errorData;
    QByteArray eventType;
    bool haveData = false;
    bool haveField = false;
    for (const QByteArray &line : event.split('\n')) {
        if (line.isEmpty())
            continue;
        if (line.startsWith(':')) {
            haveField = true; // comment / keep-alive
            continue;
        }
        const int colon = line.indexOf(':');
        const QByteArray field = colon < 0 ? line : line.left(colon);
        QByteArray value = colon < 0 ? QByteArray() : line.mid(colon + 1);
        if (value.startsWith(' '))
            value.remove(0, 1);
        if (field == "data") {
            if (haveData)
                data += '\n';
            data += value;
            haveData = true;
            haveField = true;
        } else if (field == "error") {
            if (!errorData.isEmpty())
                errorData += '\n';
            errorData += value;
            haveField = true;
        } else if (field == "event") {
            eventType = value.trimmed();
            haveField = true;
        } else if (field == "id" || field == "retry") {
            haveField = true;
        }
    }

    if (!haveField) {
        const QByteArray raw = event.trimmed();
        if (raw.isEmpty())
            return;
        QJsonObject obj;
        if (parseJsonObject(raw, &obj))
            onChunk(obj);
        else
            onError(QString::fromUtf8(raw.left(500)));
        return;
    }

    if (eventType == "error" && haveData) {
        errorData = data;
        data.clear();
    }

    if (!errorData.trimmed().isEmpty()) {
        QJsonObject obj;
        if (parseJsonObject(errorData, &obj))
            onChunk(obj.contains(QStringLiteral("error"))
                        ? obj
                        : QJsonObject{{QStringLiteral("error"), obj}});
        else
            onError(QString::fromUtf8(errorData.trimmed().left(500)));
    }

    data = data.trimmed();
    if (data.isEmpty() || data == "[DONE]")
        return;

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(data, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        qCWarning(llamaChatNetwork).noquote()
            << "Skipping malformed SSE event:" << err.errorString() << data.left(200);
        return;
    }
    onChunk(doc.object());
}

// Call before any other finished() handler: the buffered final event is flushed by a
// finished() connection that must run before the handler that consumes the result.
static void readSSEStream(QNetworkReply *reply,
                          std::function<void(const QJsonObject &)> onChunk,
                          std::function<void(const QString &)> onError)
{
    // Persistent per-reply buffer: a read can end in the middle of an
    // event, whose remainder arrives with the next read.
    auto buffer = std::make_shared<QByteArray>();

    auto drain = [buffer, onChunk, onError](bool flush) {
        // A "\r" at the end of a read stays in the buffer until its "\n"
        // arrives, so normalizing the whole buffer every time is enough.
        buffer->replace("\r\n", "\n");
        while (true) {
            const int pos = buffer->indexOf("\n\n");
            if (pos < 0)
                break;
            const QByteArray event = buffer->left(pos);
            buffer->remove(0, pos + 2);
            dispatchSSEEvent(event, onChunk, onError);
        }
        if (flush && !buffer->trimmed().isEmpty()) {
            const QByteArray event = *buffer;
            buffer->clear();
            dispatchSSEEvent(event, onChunk, onError);
        }
    };

    QObject::connect(reply, &QNetworkReply::readyRead, reply, [reply, buffer, drain]() {
        const QByteArray data = reply->readAll();
        qCDebug(llamaChatNetwork).noquote() << "readSSEStream:" << data;
        buffer->append(data);
        drain(false);
    });
    QObject::connect(reply, &QNetworkReply::finished, reply, [reply, buffer, drain]() {
        buffer->append(reply->readAll());
        drain(true);
    });
}

// Appends a visible note (a Markdown block quote) to the assistant message
// \a pm, closing a still-open thinking section first so the note is not
// folded into the "Thought" block.
static void appendNoteToMessage(Message &pm, const QString &note)
{
    if (!pm.haveContent && pm.content.startsWith(ThinkingSectionParser::startToken())) {
        pm.content += ThinkingSectionParser::endToken();
        pm.haveContent = true;
    }
    QString quoted = note.trimmed();
    quoted.replace(QLatin1Char('\n'), QLatin1String("\n> "));
    if (!pm.content.trimmed().isEmpty())
        pm.content += QStringLiteral("\n\n");
    pm.content += QStringLiteral("> ") + quoted;
}

static QString errorNote(const QString &error)
{
    return QStringLiteral("**%1** %2").arg(Tr::tr("Error:"), error.trimmed());
}

// Drops the tool calls of \a extra (a stopped or failed turn must not
// leave tool calls without matching tool results in the history).
static void removeToolCalls(QList<QVariantMap> &extra)
{
    extra.removeIf([](const QVariantMap &e) { return e.contains(QStringLiteral("tool_calls")); });
}

void ChatManager::generateMessage(const QString &convId,
                                  qint64 leafNodeId,
                                  std::function<void(qint64)> onChunk)
{
    if (isGenerating(convId))
        return;

    // Pick up skill changes from disk for the upcoming turn. The system
    // message and the skill tool share this scan for the whole turn, so
    // they always agree on what exists.
    Skills::clearCache();

    auto currMsgs = m_storage->getMessages(convId);
    auto leafMsgs = m_storage->filterByLeafNodeId(currMsgs, leafNodeId, false);

    // prepare pending msg
    Message pending{};
    pending.id = QDateTime::currentMSecsSinceEpoch();
    pending.convId = convId;
    pending.type = "text";
    pending.timestamp = pending.id;
    pending.role = "assistant";
    pending.content = QString();
    pending.parent = leafNodeId;
    pending.children.clear();
    m_pendingMessages.insert(convId, pending);

    // The "Human Editor" endpoint: a human writes the reply, not the server; task
    // conversations always run against a real model.
    if (isHumanEditor() && !m_taskConfigs.contains(convId)) {
        emit humanEditorReplyReady(convId);
        return;
    }

    // Fresh tool-call aggregation state for this stream (per conversation -
    // several chats may stream in parallel).
    m_streamingToolCalls.insert(convId, {});
    m_streamStatus.insert(convId, {});

    m_abortControllers[convId] = nullptr; // will hold the reply

    sendChatRequest(
        convId,
        [leafMsgs, convId, this](QJsonObject &payload) {
            payload["messages"] = normalizeMsgsForAPI(leafMsgs);
            // Tools stay advertised on the handoff turn: dropping them would invalidate the warm
            // prompt cache; m_handoffTurns is kept until the document is written.
            if (settings().toolsEnabled()) {
                const auto it = m_taskConfigs.constFind(convId);
                if (it != m_taskConfigs.constEnd()) {
                    QStringList allowed = it->allowedTools.isEmpty()
                        ? settings().enabledToolsList()
                        : it->allowedTools;
                    allowed.removeAll(QStringLiteral("task")); // no recursion
                    addToolsToPayload(payload, &allowed);
                    // First sub-agent turn: force a tool call so smaller models start working
                    // instead of narrating a plan; later turns stay free.
                    if (leafMsgs.size() <= 1)
                        payload[QStringLiteral("tool_choice")] = QStringLiteral("required");
                } else {
                    addToolsToPayload(payload);
                }
            }

            // custom JSON from settings (if any)
            if (!settings().customJson.value().isEmpty()) {
                QJsonDocument d = QJsonDocument::fromJson(settings().customJson.value().toUtf8());
                if (d.isObject())
                    for (auto it = d.object().constBegin(); it != d.object().constEnd(); ++it)
                        payload[it.key()] = it.value();
            }
        },
        onChunk);
}

void ChatManager::followUpQuestions(const QString &convId,
                                    qint64 leafNodeId,
                                    std::function<void(const QStringList &)> onSuccess)
{
    // The "Follow up" status bar button can be used to switch the
    // suggestions off without having to change the settings page.
    if (!settings().followUpEnabled.value())
        return;

    auto allMsgs = m_storage->getMessages(convId);
    auto leafMsgs = m_storage->filterByLeafNodeId(allMsgs, leafNodeId, false);

    // Only the most recent messages are needed to suggest follow-ups; sending
    // the whole history is expensive for long conversations or dense models.
    static constexpr int kFollowUpContextMessages = 6;
    auto recentMsgs = leafMsgs.mid(qMax(0, leafMsgs.size() - kFollowUpContextMessages));

    QJsonArray msgArray = normalizeMsgsForAPI(recentMsgs, /*includeTools=*/false);

    QJsonArray parts;
    QJsonObject txt;
    txt["type"] = "text";
    // User-editable prompt ("Prompts" settings page); fall back to the
    // built-in default if it was cleared.
    const QString followUpPrompt = settings().followUpPrompt.value().trimmed();
    txt["text"] = followUpPrompt.isEmpty() ? defaultFollowUpPrompt() : followUpPrompt;
    parts.append(txt);
    QJsonObject prompt;
    prompt["role"] = "user";
    prompt["content"] = parts;
    msgArray.append(prompt);

    QJsonObject payload;
    payload["messages"] = msgArray;
    payload["stream"] = false;
    payload["cache_prompt"] = true;
    payload["reasoning_format"] = "deepseek";
    payload["reasoning_in_content"] = "false";
    QJsonObject responseFormat;
    responseFormat["type"] = "json_object";
    payload["response_format"] = responseFormat;
    addAuxiliaryPayloadParams(payload, /*maxTokens=*/512);

    QNetworkRequest req(QUrl(settings().chatEndpoint.value() + "/v1/chat/completions"));
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    if (!settings().chatApiKey.value().isEmpty())
        req.setRawHeader("Authorization", ("Bearer " + settings().chatApiKey.value()).toUtf8());

    QNetworkReply *reply = m_network.post(req, QJsonDocument(payload).toJson());
    m_followUpReplies.insert(convId, reply);

    QObject::connect(reply, &QNetworkReply::finished, [reply, onSuccess, convId, this]() {
        m_followUpReplies.remove(convId);
        reply->deleteLater();

        if (reply->error() != QNetworkReply::NoError) {
            qCWarning(llamaChatNetwork) << "Follow-up request failed:" << reply->errorString();
            return;
        }

        QByteArray data = reply->readAll();
        QJsonDocument doc = QJsonDocument::fromJson(data);
        if (!doc.isObject()) {
            qCWarning(llamaChatNetwork) << "Follow-up JSON malformed";
            return;
        }

        QJsonObject obj = doc.object();
        QJsonArray choices = obj.value("choices").toArray();
        if (choices.isEmpty())
            return;

        QJsonObject choice = choices[0].toObject();
        QJsonObject message = choice.value("message").toObject();

        QString content = message.value("content").toString().trimmed();
        if (content.isEmpty())
            return;

        // The response should be a JSON object {"follow_ups": [...]}, but
        // salvage the object in case the model wraps it in extra text
        // (e.g. leftover thinking text or markdown fences).
        if (!content.startsWith('{')) {
            auto idx = content.indexOf('{');
            if (idx == -1)
                return;
            content = content.mid(idx);
        }
        if (!content.endsWith('}')) {
            auto idx = content.lastIndexOf('}');
            if (idx == -1)
                return;
            content = content.left(idx + 1);
        }

        QJsonParseError err;
        QJsonDocument parsed = QJsonDocument::fromJson(content.toUtf8(), &err);
        if (err.error != QJsonParseError::NoError) {
            qCWarning(llamaChatNetwork) << "Could not parse follow-up JSON:" << err.errorString();
            qCWarning(llamaChatNetwork) << "The faulty content was:" << content.toUtf8();
            return;
        }

        QJsonArray arr;
        if (parsed.isObject())
            arr = parsed.object().value("follow_ups").toArray();
        else if (parsed.isArray())
            arr = parsed.array();

        QStringList questions;
        for (const QJsonValue &v : arr)
            if (v.isString())
                questions.append(v.toString());

        if (!questions.isEmpty() && onSuccess)
            onSuccess(questions);
    });
}

void ChatManager::cancelTitleSummary(const QString &convId)
{
    if (m_titleSummaryReplies.contains(convId)) {
        auto r = m_titleSummaryReplies.take(convId);
        r->abort();
        r->deleteLater();
    }
}

void ChatManager::cancelFollowUp(const QString &convId)
{
    if (m_followUpReplies.contains(convId)) {
        auto r = m_followUpReplies.take(convId);
        r->abort();
        r->deleteLater();
    }
}

Conversation ChatManager::currentConversation()
{
    return m_storage->getOneConversation(m_activeConvId);
}

void ChatManager::setCurrentConversation(const QString &convId)
{
    m_activeConvId = convId;
}

Conversation ChatManager::createConversation(const QString &name)
{
    return m_storage->createConversation(name, {}, toolsWorkingDirectory().toFSPathString());
}

Conversation ChatManager::createTaskConversation(const QString &name)
{
    m_taskConvCreationPending = true;
    // m_activeConvId is still the spawning conversation (createTaskConversation() does not
    // change it), so it becomes the parent in the conversations tree.
    Conversation conv = m_storage->createConversation(name, m_activeConvId,
                                                      toolsWorkingDirectory().toFSPathString());
    m_taskConvCreationPending = false;
    m_taskConversations.insert(conv.id);
    return conv;
}

void ChatManager::configureTaskConversation(const QString &convId,
                                            const QString &systemPrompt,
                                            const QStringList &allowedTools)
{
    TaskConversationConfig config;
    config.systemPrompt = systemPrompt;
    config.allowedTools = allowedTools;
    m_taskConfigs.insert(convId, config);
}

QList<Conversation> ChatManager::allConversations()
{
    return m_storage->getAllConversations();
}

void ChatManager::summarizeConversationTitle(const QString &convId,
                                             qint64 leafNodeId,
                                             std::function<void(const QString &)> onSuccess)
{
    auto msgs = m_storage->getMessages(convId);
    auto leafMsgs = m_storage->filterByLeafNodeId(msgs, leafNodeId, false);

    QJsonArray msgArray = normalizeMsgsForAPI(leafMsgs, /*includeTools=*/false);
    QJsonObject payload;

    // Append the prompt that asks for the title
    QJsonArray parts;
    QJsonObject txt;
    txt["type"] = "text";
    // User-editable prompt ("Prompts" settings page); fall back to the
    // built-in default if it was cleared.
    const QString titlePrompt = settings().titlePrompt.value().trimmed();
    txt["text"] = titlePrompt.isEmpty() ? defaultTitlePrompt() : titlePrompt;
    parts.append(txt);
    QJsonObject prompt;
    prompt["role"] = "user";
    prompt["content"] = parts;

    msgArray.append(prompt);
    payload["messages"] = msgArray;

    // Short housekeeping request - capped token budget, no streaming
    payload["stream"] = false;
    payload["cache_prompt"] = true;
    payload["reasoning_format"] = "deepseek";
    payload["reasoning_in_content"] = "false";
    addAuxiliaryPayloadParams(payload, /*maxTokens=*/64);

    QNetworkRequest req(QUrl(settings().chatEndpoint.value() + "/v1/chat/completions"));
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    if (!settings().chatApiKey.value().isEmpty())
        req.setRawHeader("Authorization", ("Bearer " + settings().chatApiKey.value()).toUtf8());

    QNetworkReply *reply = m_network.post(req, QJsonDocument(payload).toJson());
    m_titleSummaryReplies.insert(convId, reply);

    QObject::connect(reply, &QNetworkReply::finished, [reply, onSuccess, this, convId]() {
        m_titleSummaryReplies.remove(convId);
        reply->deleteLater();

        if (reply->error() != QNetworkReply::NoError) {
            qCWarning(llamaChatNetwork) << "Title summary request failed:" << reply->errorString();
            return;
        }

        QByteArray data = reply->readAll();
        QJsonDocument doc = QJsonDocument::fromJson(data);
        if (!doc.isObject()) {
            qCWarning(llamaChatNetwork) << "Title summary JSON malformed";
            return;
        }

        QJsonObject obj = doc.object();
        QJsonArray choices = obj.value("choices").toArray();
        if (choices.isEmpty())
            return;

        QJsonObject choice = choices[0].toObject();
        QJsonObject message = choice.value("message").toObject();
        QString title = message.value("content").toString().trimmed();

        if (!title.isEmpty())
            onSuccess(title);
    });
}

// Fallback token budget for the handoff document, used only when the
// server's context size is unknown (the real budget is the context
// remaining beyond the handoff threshold, see handoffMaxTokens()).
static constexpr int kHandoffFallbackMaxTokens = 1500;

// Token budget for the handoff document: the part of the context window the handoff
// threshold leaves free - the turn's prompt is right at the threshold.
int ChatManager::handoffMaxTokens() const
{
    const int maxCtx = serverProps().n_ctx;
    const int threshold = settings().handoffThreshold();
    if (maxCtx > 0 && threshold < 100)
        return (100 - threshold) * maxCtx / 100;
    return kHandoffFallbackMaxTokens;
}

bool ChatManager::handoffConversation(const QString &convId, qint64 leafNodeId)
{
    if (!settings().autoHandoff.value())
        return false;
    // A reply (or the handoff document) is already in flight: the next
    // quiet point triggers the handoff again.
    if (isGenerating(convId))
        return false;
    // "Human Editor" mode: the finished handler that creates the continuation never runs, so
    // the m_handoffTurns flag would leak into the next real turn.
    if (isHumanEditor())
        return false;

    auto msgs = m_storage->getMessages(convId);
    if (msgs.isEmpty())
        return false;
    auto leafMsgs = m_storage->filterByLeafNodeId(msgs, leafNodeId, false);

    // The original conversation stays above the threshold after a handoff: hand off again
    // only once the branch has grown since the last handoff (a different branch is allowed).
    const auto it = m_lastHandoffLeaf.constFind(convId);
    if (it != m_lastHandoffLeaf.constEnd()) {
        int handoffIndex = -1;
        for (int i = 0; i < leafMsgs.size(); ++i) {
            if (leafMsgs.at(i).id == it.value()) {
                handoffIndex = i;
                break;
            }
        }
        if (handoffIndex >= 0 && leafMsgs.size() - handoffIndex < 6) {
            qCInfo(llamaChatNetwork)
                << "Skipping handoff of" << convId << ": only"
                << leafMsgs.size() - handoffIndex
                << "messages since the last handoff";
            return false;
        }
    }

    // The handoff prompt is a regular user message, so the document reuses the warm prompt
    // cache and is seeded into a new conversation; the prompt is user-editable (built-in fallback).
    const QString prompt = settings().handoffPrompt.value().trimmed();
    Message promptMsg;
    promptMsg.convId = convId;
    promptMsg.type = "text";
    promptMsg.timestamp = QDateTime::currentMSecsSinceEpoch();
    promptMsg.role = "user";
    promptMsg.content = Tr::tr("Creating a new conversation to continue this one...")
            + QLatin1String("\n\n")
            + (prompt.isEmpty() ? defaultHandoffPrompt() : prompt);

    // A user message breaks any tool-call streak (runaway guard), and the
    // queued steering messages were sent before this one.
    m_consecutiveToolTurns.remove(convId);
    m_toolCallLoopDetectors.remove(convId);
    cancelLoopJudge(convId);
    promptMsg.parent = flushSteeringQueue(convId, leafNodeId);
    m_storage->appendMsg(promptMsg, promptMsg.parent);

    m_handoffTurns.insert(convId, HandoffTurn{promptMsg.id, promptMsg.parent});
    generateMessage(convId, promptMsg.id, [](qint64) {});
    return true;
}

void ChatManager::createHandoffContinuation(const QString &convId,
                                            qint64 handoffLeaf,
                                            const QString &document)
{
    // Small models sometimes wrap the document in a markdown code fence.
    QString handoff = document.trimmed();
    if (handoff.startsWith(QLatin1String("```"))) {
        const int nl = handoff.indexOf(QLatin1Char('\n'));
        if (nl > 0)
            handoff = handoff.mid(nl + 1);
        if (handoff.endsWith(QLatin1String("```")))
            handoff.chop(3);
        handoff = handoff.trimmed();
    }
    if (handoff.isEmpty()) {
        qCWarning(llamaChatNetwork)
            << "Handoff of" << convId << "discarded: the document is empty.";
        return;
    }

    // The original conversation keeps the prompt and the document; if it
    // was deleted meanwhile there is nothing to continue.
    const Conversation original = m_storage->getOneConversation(convId);
    if (original.currNode < 0) {
        qCWarning(llamaChatNetwork)
            << "Handoff of" << convId << "discarded: the conversation was deleted";
        return;
    }

    // The handoff document becomes the first user message of the
    // continuation: sendMessage() generates the reply right away, so the
    // new conversation picks up the work at the next steps.
    QString newName = sanitizeConversationName(
        Tr::tr("Continuation of %1").arg(original.name));
    Conversation fresh = createConversation(newName);
    const QString seed = Tr::tr(
        "This conversation continues the work of a previous conversation "
        "whose context window ran out. The handoff document below "
        "describes the task, the current state and the next steps. "
        "Continue from the next steps.\n\n") + handoff;
    sendMessage(fresh.id, fresh.currNode, seed, {}, [](qint64) {});

    m_lastHandoffLeaf.insert(convId, handoffLeaf);

    Core::EditorManager::openEditorWithContents(Constants::LLAMACPP_VIEWER_ID,
                                                &newName,
                                                fresh.id.toUtf8(),
                                                fresh.id);
}

void ChatManager::failTurn(Message pm, const QString &error)
{
    const QString convId = pm.convId;
    // A new turn may have started meanwhile (e.g. the user sent a message
    // while the history was being summarized); committing the error now
    // would graft it onto the old branch.
    if (isGenerating(convId)) {
        qCWarning(llamaChatNetwork) << "Turn of" << convId << "failed:" << error;
        return;
    }
    if (m_storage->getOneConversation(convId).currNode < 0)
        return; // conversation gone

    removeToolCalls(pm.extra);
    appendNoteToMessage(pm, errorNote(error));
    m_storage->appendMsg(pm, pm.parent);

    if (m_taskConversations.remove(convId))
        emit taskConversationFinished(convId, pm.content, false);
}

void ChatManager::stopGenerating(const QString &convId)
{
    // While a tool is running there is no pending message (the assistant
    // message was already committed when the stream ended), so the guard
    // must also accept "busy" conversations.
    if (!m_pendingMessages.contains(convId) && m_runningTools.value(convId) == 0)
        return;

    // Taken out of the map first: abort() emits finished() synchronously,
    // and the finished handler must see the stream as stopped (no tool
    // execution, no further turn).
    if (const QPointer<QNetworkReply> controller = m_abortControllers.take(convId)) {
        if (m_streamStatus.contains(convId))
            m_streamStatus[convId].stopped = true;
        controller->abort();
        if (controller)
            controller->deleteLater();
    }

    // Running tools cannot be aborted the network way: ask each to stop and remember not to
    // continue the conversation once they report back (cleared in the toolFinished callback).
    if (m_runningTools.value(convId) > 0) {
        m_stopRequested.insert(convId);
        for (const auto &tool : m_activeTools.value(convId))
            if (tool)
                tool->abort();
    }

    // A stopped run is a fresh start: drop any in-flight loop-judge verdict (the detector
    // window is kept, so a resumed loop is still recognized).
    cancelLoopJudge(convId);
}

void ChatManager::replaceMessageAndGenerate(const QString &convId,
                                            qint64 parentNodeId,
                                            const QString &content,
                                            const QList<QVariantMap> &extra,
                                            std::function<void(qint64)> onChunk)
{
    if (isGenerating(convId))
        return;

    // A user-initiated replace breaks any tool-call streak (runaway guard),
    // and the steering messages queued for the old branch are stale.
    m_consecutiveToolTurns.remove(convId);
    m_toolCallLoopDetectors.remove(convId);
    cancelLoopJudge(convId);
    m_steeringQueue.remove(convId);
    emit steeringQueueChanged(convId, 0);

    if (!content.isEmpty()) {
        auto now = QDateTime::currentMSecsSinceEpoch();
        Message newMsg;
        newMsg.convId = convId;
        newMsg.type = "text";
        newMsg.timestamp = now;
        newMsg.role = "user";
        newMsg.content = content;
        newMsg.parent = parentNodeId;
        newMsg.children.clear();
        newMsg.extra = extra;

        m_storage->appendMsg(newMsg, parentNodeId);
        parentNodeId = newMsg.id;
    }

    onChunk(parentNodeId);
    generateMessage(convId, parentNodeId, onChunk);
}

bool ChatManager::isHumanEditor() const
{
    return m_selectedModel == QLatin1String(Constants::HUMAN_EDITOR_MODEL_ID);
}

void ChatManager::commitHumanEditorMessage(const QString &convId, const QString &content)
{
    auto it = m_pendingMessages.find(convId);
    if (it == m_pendingMessages.end())
        return;

    Message pm = it.value();
    pm.content = content;
    m_pendingMessages.erase(it);

    // Emits messageAppended (pendingId = the pending message's id), which
    // the chat UI uses to finalize the reply bubble.
    m_storage->appendMsg(pm, pm.parent);
}

void ChatManager::abortHumanEditorMessage(const QString &convId)
{
    if (m_pendingMessages.remove(convId))
        emit humanEditorAborted(convId);
}

void ChatManager::updateMessageContent(const QString &convId, qint64 msgId, const QString &content)
{
    for (Message m : m_storage->getMessages(convId)) {
        if (m.id != msgId)
            continue;
        m.content = content;
        // Emits messageContentUpdated, which the chat UI uses to re-render
        // the message in place.
        m_storage->updateMessageContent(m);
        return;
    }
}

void ChatManager::registerHumanEditorSession(Core::IDocument *document,
                                             Core::IEditor *editor,
                                             const QString &convId,
                                             qint64 msgId,
                                             const QString &filePath)
{
    if (!document)
        return;
    m_humanEditorSessions.insert(document,
                                 HumanEditorSession{convId, msgId, document, editor, filePath});
}

bool ChatManager::isHumanEditorDocument(const Core::IDocument *document) const
{
    return m_humanEditorSessions.contains(document);
}

Core::IEditor *ChatManager::humanEditorEditor(const QString &convId, bool pendingOnly) const
{
    for (const HumanEditorSession &session : std::as_const(m_humanEditorSessions)) {
        if (session.convId != convId)
            continue;
        if (pendingOnly && session.msgId > 0)
            continue;
        return session.editor;
    }
    return nullptr;
}

LlamaCppServerProps ChatManager::serverProps() const
{
    // Router mode: the server-level /props is a dummy (no model details);
    // the selected model's details are cached by refreshModelProps().
    if (m_serverProps.role == QLatin1String("router") && !m_modelPropsId.isEmpty()
        && m_modelPropsId == m_selectedModel)
        return m_modelProps;
    return m_serverProps;
}

static Message createToolMessage(const Message &assistantCall, const QString &callId)
{
    Message toolMsg;
    toolMsg.convId = assistantCall.convId;
    toolMsg.type = "text";
    toolMsg.timestamp = QDateTime::currentMSecsSinceEpoch();
    toolMsg.role = "tool";
    toolMsg.content = QString();
    toolMsg.parent = assistantCall.id; // link to the assistant that called it
    toolMsg.children.clear();

    // Only this message's own call: a still-running bubble cannot match
    // by tool_call_id yet (the result arrives later), so it must not
    // carry its siblings' calls.
    for (const QVariantMap &e : assistantCall.extra) {
        if (!e.contains("tool_calls"))
            continue;
        QJsonArray calls;
        for (const QJsonValue &v : e.value("tool_calls").toJsonArray())
            if (v.toObject().value("id").toString() == callId)
                calls.append(v);
        if (calls.isEmpty())
            continue;
        QVariantMap copy = e;
        copy["tool_calls"] = calls;
        toolMsg.extra << copy;
    }
    return toolMsg;
}

namespace {

// A base64 image is pure token cost: image parts are kept only in the last few messages and
// replaced by a text note in older tool results.
constexpr int kImageContextMessages = 3;

QJsonValue toolResultContentForApi(const QJsonValue &content, bool keepImages)
{
    if (keepImages || !content.isArray())
        return content;
    QJsonArray parts;
    bool hasImage = false;
    for (const QJsonValue &part : content.toArray()) {
        const QJsonObject obj = part.toObject();
        if (obj.value(QStringLiteral("type")).toString() == QLatin1String("image_url")) {
            hasImage = true;
            QJsonObject note;
            note[QStringLiteral("type")] = QStringLiteral("text");
            note[QStringLiteral("text")] = QStringLiteral("[image omitted from context]");
            parts.append(note);
        } else {
            parts.append(part);
        }
    }
    return hasImage ? QJsonValue(parts) : content;
}

} // namespace

QJsonArray ChatManager::normalizeMsgsForAPI(const QVector<Message> &msgs, bool includeTools)
{
    QJsonArray res;

    // Parallel tool calls: the leaf-path filter keeps only one sibling result, so collect the
    // missing ones (a dangling tool_call violates the protocol), keyed for tool_calls order.
    QHash<qint64, QHash<QString, const Message *>> toolResultsByCall;
    QHash<qint64, QStringList> toolCallOrder;
    // Kept alive for the whole function: toolResultsByCall stores pointers
    // into it for the sibling results fetched from storage (a use of a
    // block-scoped vector here was a use-after-free).
    QVector<Message> allMessages;
    if (includeTools && !msgs.isEmpty()) {
        QSet<qint64> keptIds;
        bool hasToolCalls = false;
        QSet<QString> callIds;
        QSet<QString> resultIds;
        for (const Message &m : msgs) {
            keptIds.insert(m.id);
            for (const QVariantMap &e : m.extra) {
                if (m.role == "assistant" && e.contains("tool_calls")) {
                    hasToolCalls = true;
                    for (const QJsonValue &v : e["tool_calls"].toJsonArray()) {
                        const QString id = v.toObject().value("id").toString();
                        callIds.insert(id);
                        toolCallOrder[m.id].append(id);
                    }
                } else if (m.role == "tool" && e.contains("tool_result")) {
                    const QString id = e["tool_result"].toJsonObject()
                                          .value("tool_call_id").toString();
                    resultIds.insert(id);
                    toolResultsByCall[m.parent].insert(id, &m);
                }
            }
        }
        // Only fetch the conversation from storage when the leaf-path filter
        // actually dropped a result; a full getMessages() per request is
        // wasteful in long conversations.
        const QSet<QString> unresolved = callIds - resultIds;
        if (hasToolCalls && !unresolved.isEmpty()) {
            allMessages = m_storage->getMessages(msgs.first().convId);
            for (const Message &m : allMessages) {
                if (m.role != "tool" || keptIds.contains(m.id))
                    continue;
                for (const QVariantMap &e : m.extra)
                    if (e.contains("tool_result")) {
                        toolResultsByCall[m.parent].insert(
                            e["tool_result"].toJsonObject().value("tool_call_id").toString(),
                            &m);
                        break;
                    }
            }
        }
    }

    QString sysMsgText = LlamaCpp::settings().systemMessage.value();
    const bool isTaskConversation = !msgs.isEmpty()
            && m_taskConfigs.contains(msgs.first().convId);
    if (!msgs.isEmpty()) {
        // Task conversations run with their own (sub-agent) system prompt.
        const auto it = m_taskConfigs.constFind(msgs.first().convId);
        if (it != m_taskConfigs.constEnd() && !it->systemPrompt.trimmed().isEmpty())
            sysMsgText = it->systemPrompt;
    }
    if (!isTaskConversation) {
        // Append the project instructions (AGENTS.md / CLAUDE.md) for
        // regular conversations; task conversations get their own sub-agent
        // system prompt and no ambient project context.
        Project *project = ProjectManager::startupProject();
        if (project && projectInstructionsEnabled(project)) {
            const QString instructions = loadProjectInstructions(project->projectDirectory());
            if (!instructions.isEmpty())
                sysMsgText = sysMsgText.trimmed().isEmpty()
                        ? instructions
                        : sysMsgText + QStringLiteral("\n\n") + instructions;
        }

        // Advertise the enabled skills (name + description) so the model
        // can load the matching one with the skill tool when a task calls
        // for it.
        if (settings().toolsEnabled() && isToolEnabled(QStringLiteral("skill"))) {
            const QString skillsPrompt = Skills::formatForPrompt(Skills::enabledSkills());
            if (!skillsPrompt.isEmpty())
                sysMsgText = sysMsgText.trimmed().isEmpty()
                        ? skillsPrompt
                        : sysMsgText + QStringLiteral("\n\n") + skillsPrompt;
        }
    }
    if (!sysMsgText.trimmed().isEmpty()) {
        QJsonObject sys;
        sys["role"] = "system";
        sys["content"] = sysMsgText;
        res.append(sys);
    }

    // Tool results re-emitted in call order after their assistant message
    // (must not be emitted again at their natural position in \a msgs).
    QSet<qint64> emittedToolMsgIds;
    for (int i = 0; i < msgs.size(); ++i) {
        const Message &msg = msgs.at(i);
        if (msg.role == "tool" && emittedToolMsgIds.contains(msg.id))
            continue;
        // Auxiliary requests (title, follow-up) send a tool-free history:
        // tool calls in the messages would make the model answer with a
        // tool call of its own even though no tools are advertised.
        if (!includeTools && msg.role == "tool")
            continue;
        const bool keepImages = msgs.size() - i <= kImageContextMessages;
        if (msg.role != "user" || msg.extra.isEmpty()) {
            QJsonObject out;
            out["role"] = msg.role;
            out["content"] = msg.content;

            if (msg.role == "assistant") {
                if (includeTools) {
                    for (const QVariantMap &e : msg.extra) {
                        if (e.contains("tool_calls"))
                            out["tool_calls"] = e["tool_calls"].toJsonArray();
                    }
                }
                // Send the inline thinking via reasoning_content like the web UI (stripped when
                // the setting asks); a thinking-only message keeps its content as-is.
                const auto [thinking, rest] =
                        ThinkingSectionParser::parseThinkingSection(msg.content);
                if (!thinking.isEmpty() && !rest.trimmed().isEmpty()) {
                    out["content"] = rest;
                    if (!settings().excludeReasoningFromContext.value())
                        out["reasoning_content"] = thinking;
                }
            } else if (msg.role == "tool") {
                for (const QVariantMap &e : msg.extra) {
                    if (e.contains("tool_result")) {
                        QJsonObject toolOut = e["tool_result"].toJsonObject();
                        toolOut["content"] =
                                toolResultContentForApi(toolOut.value("content"), keepImages);
                        res.append(toolOut);
                    }
                }
                // Content is always empty (the result lives in the tool_result extra, already emitted);
                // appending `out` too would add an empty tool message without a tool_call_id.
                continue;
            }

            res.append(out);

            // Emit the parallel batch's tool results right after their assistant message, in
            // tool_calls order (the leaf result is re-emitted here and skipped at its own position).
            if (includeTools && msg.role == "assistant") {
                const auto rit = toolResultsByCall.constFind(msg.id);
                if (rit != toolResultsByCall.constEnd()) {
                    auto emitToolResult = [&res, &emittedToolMsgIds, keepImages](
                                              const Message &sib) {
                        for (const QVariantMap &e : sib.extra) {
                            if (e.contains("tool_result")) {
                                QJsonObject toolOut = e["tool_result"].toJsonObject();
                                toolOut["content"] = toolResultContentForApi(
                                    toolOut.value("content"), keepImages);
                                res.append(toolOut);
                            }
                        }
                        // No empty mirror: the result above is the one and only tool message
                        // for this call (an empty duplicate would be a protocol deviation).
                        emittedToolMsgIds.insert(sib.id);
                    };
                    for (const Message *sib : orderedToolResults(
                                 *rit, toolCallOrder.value(msg.id)))
                        emitToolResult(*sib);
                }
            }

            continue;
        }

        // user msg with extra - build array of parts
        QJsonArray parts;
        for (const QVariantMap &e : msg.extra) {
            if (e.value("type").toString() == "context") {
                QJsonObject p;
                p["type"] = "text";
                p["text"] = e.value("content").toString();
                parts.append(p);
            } else if (e.value("type").toString() == "textFile") {
                QJsonObject p;
                p["type"] = "text";
                p["text"] = QString("File: %1\nContent:\n\n%2")
                                .arg(e.value("name").toString())
                                .arg(e.value("content").toString());
                parts.append(p);
            } else if (e.value("type").toString() == "imageFile") {
                QJsonObject p;
                p["type"] = "image_url";
                p["image_url"] = QJsonObject{{"url", e.value("base64Url").toString()}};
                parts.append(p);
            } else if (e.value("type").toString() == "audioFile") {
                QJsonObject p;
                p["type"] = "input_audio";
                p["input_audio"] = QJsonObject{{"data", e.value("base64Data").toString()},
                                               {"format",
                                                e.value("mimeType").toString().contains("wav")
                                                    ? "wav"
                                                    : "mp3"}};
                parts.append(p);
            }
        }

        // user text at the end
        QJsonObject txt;
        txt["type"] = "text";
        txt["text"] = msg.content;
        parts.append(txt);

        QJsonObject out;
        out["role"] = msg.role;
        out["content"] = parts;
        res.append(out); // we only need the role/content to build APIMessage
    }
    return res;
}

void ChatManager::finalizeToolCallBatch(StreamingToolCalls &state)
{
    if (!state.openBatch)
        return;
    state.indexOffset = state.calls.size();
    state.openBatch = false;
}

QList<const Message *> ChatManager::orderedToolResults(
        const QHash<QString, const Message *> &results, const QStringList &callOrder)
{
    QList<const Message *> ordered;
    if (callOrder.isEmpty()) {
        for (const Message *sib : results)
            ordered.append(sib);
        return ordered;
    }
    QSet<QString> emitted;
    for (const QString &callId : callOrder) {
        const auto it = results.constFind(callId);
        if (it == results.constEnd())
            continue;
        ordered.append(it.value());
        emitted.insert(callId);
    }
    // Results whose call id the model did not reference (should not happen)
    // still get sent, in \a results' iteration order, so no tool result is
    // ever lost.
    for (auto it = results.constBegin(); it != results.constEnd(); ++it)
        if (!emitted.contains(it.key()))
            ordered.append(it.value());
    return ordered;
}

// Appends \a tool to \a committed as a single-entry "tool_calls" extra, kept in slot (call)
// order, not completion order: a later call can finish streaming before an earlier one.
static void commitToolCall(QList<QVariantMap> *committed, const ToolCall &tool, int index)
{
    QVariantMap extra;
    extra["tool_calls"] = QJsonArray{
        QJsonObject{{"id", tool.id},
                    {"type", "function"},
                    {"function",
                     QJsonObject{{"name", tool.name}, {"arguments", tool.arguments}}}}};
    extra["tool_call_index"] = index;
    int pos = committed->size();
    while (pos > 0 && committed->at(pos - 1).value("tool_call_index").toInt() > index)
        --pos;
    committed->insert(pos, extra);
}

void ChatManager::mergeToolCallDeltas(StreamingToolCalls &state,
                                      const QJsonArray &deltas,
                                      QList<QVariantMap> *committed)
{
    for (const QJsonValue &tcVal : deltas) {
        const QJsonObject tc = tcVal.toObject();
        const QString toolId = tc.value("id").toString();

        // llama-server restarts the per-batch index at 0 after an interleaved text chunk, so
        // re-base each new batch onto the calls collected so far; index-less deltas append at the end.
        const QJsonValue idxVal = tc.value("index");
        const bool hasIndex = idxVal.isDouble() && idxVal.toDouble() >= 0;
        const int rawIndex = hasIndex ? int(idxVal.toDouble()) : 0;
        int index = hasIndex ? rawIndex + state.indexOffset : state.calls.size();

        // If a delta lands on a committed slot with a different id, a new batch started without
        // a text chunk; re-base it, or the call would merge into the slot and be lost.
        if (hasIndex
                && index < state.calls.size()
                && state.done.contains(index)
                && !toolId.isEmpty()
                && toolId != state.calls.at(index).id) {
            state.indexOffset = state.calls.size();
            index = rawIndex + state.indexOffset;
        }

        while (index >= state.calls.size())
            state.calls.emplace_back();

        ToolCall &tool = state.calls[index];
        if (!toolId.isEmpty())
            tool.id = toolId;

        if (tc.contains("function")) {
            const QJsonObject func = tc.value("function").toObject();
            if (func.contains("name"))
                tool.name = func.value("name").toString();
            if (func.contains("arguments"))
                tool.arguments += func.value("arguments").toString();
        }
        state.openBatch = true;

        // A call is committed once its arguments form valid JSON; the slot is kept for the rest
        // of the stream, or removing it would shift the server's indices and re-commit the call.
        if (!state.done.contains(index)) {
            QJsonParseError err;
            QJsonDocument::fromJson(tool.arguments.toUtf8(), &err);
            if (err.error == QJsonParseError::NoError) {
                // The web UI falls back to a synthetic id when the model
                // omits one, so the tool result can reference its call.
                if (tool.id.isEmpty())
                    tool.id = QStringLiteral("tool_%1").arg(index);
                if (committed)
                    commitToolCall(committed, tool, index);
                state.done.insert(index);
            }
        }
    }
}

void ChatManager::sendChatRequest(const QString &convId,
                                  const std::function<void(QJsonObject &)> &payloadBuilder,
                                  std::function<void(qint64)> onChunk)
{
    QJsonObject payload;
    payloadBuilder(payload); // <- fills the request-specific fields

    payload["stream"] = true;
    payload["cache_prompt"] = true;
    payload["reasoning_format"] = "deepseek";
    payload["reasoning_in_content"] = "false";
    if (m_handoffTurns.contains(convId)) {
        // Handoff turn: housekeeping parameters (capped budget, thinking
        // off) on the chat model, so the warm prompt cache of the previous
        // turn is reused.
        addAuxiliaryPayloadParams(payload, handoffMaxTokens(), /*useChatModel=*/true);
        // The context-usage label in the status bar.
        payload["timings_per_token"] = true;
        payload["return_progress"] = true;
    } else {
        addCommonPayloadParams(payload, m_selectedModel);
    }

    QNetworkRequest req(QUrl(settings().chatEndpoint.value() + "/v1/chat/completions"));
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    if (!settings().chatApiKey.value().isEmpty())
        req.setRawHeader("Authorization", ("Bearer " + settings().chatApiKey.value()).toUtf8());

    QNetworkReply *reply = m_network.post(req, QJsonDocument(payload).toJson());
    m_abortControllers[convId] = reply; // (same map used elsewhere)
    qCDebug(llamaChatNetwork).noquote() << "Request payload:" << QJsonDocument(payload).toJson();

    readSSEStream(
        reply,
        [this, convId, onChunk](const QJsonObject &chunk) {
            if (chunk.contains("error")) {
                const QString errMsg = errorMessageFromJson(chunk);
                const QString errType = chunk["error"].toObject()["type"].toString();
                qCWarning(llamaChatNetwork) << "SSE error:" << errMsg;
                // Recorded for the finished handler, which shows it with
                // the reply (the turn ends without visible feedback
                // otherwise).
                if (m_streamStatus.contains(convId) && m_streamStatus[convId].error.isEmpty())
                    m_streamStatus[convId].error = errMsg.isEmpty() ? errType : errMsg;
                // Context overflow (the history no longer fits): flag the pending message so the
                // finished handler ends the turn with a visible error instead of an empty reply.
                if ((isContextOverflowError(errMsg) || isContextOverflowError(errType))
                        && m_pendingMessages.contains(convId))
                    m_pendingMessages[convId].overflowError = true;
                return;
            }

            if (chunk.contains("prompt_progress")) {
                QJsonObject progressObj = chunk["prompt_progress"].toObject();
                Message &pm = m_pendingMessages[convId];

                pm.promptProgress.total = progressObj["total"].toInt();
                pm.promptProgress.cache = progressObj["cache"].toInt();
                pm.promptProgress.processed = progressObj["processed"].toInt();
                pm.promptProgress.time_ms = progressObj["time_ms"].toInteger();

                emit pendingMessageChanged(pm);
            }

            if (chunk.contains("timings")) {
                QJsonObject t = chunk["timings"].toObject();
                TimingReport tr;
                tr.cache_n = t["cache_n"].toDouble();
                tr.prompt_n = t["prompt_n"].toDouble();
                tr.prompt_ms = t["prompt_ms"].toDouble();
                tr.predicted_n = t["predicted_n"].toDouble();
                tr.predicted_ms = t["predicted_ms"].toDouble();
                m_pendingMessages[convId].timings = tr;
            }

            QJsonArray choices = chunk["choices"].toArray();
            if (!choices.isEmpty()) {
                const QString finishReason = choices[0].toObject()["finish_reason"].toString();
                if (!finishReason.isEmpty() && m_streamStatus.contains(convId))
                    m_streamStatus[convId].finishReason = finishReason;

                const QJsonObject &delta = choices[0].toObject()["delta"].toObject();

                if (delta.contains("reasoning_content")) {
                    QString reasoningAdded = delta["reasoning_content"].toString();
                    if (!reasoningAdded.isEmpty()) {
                        // A text chunk after a tool-call batch ends the
                        // batch: the next batch's indices restart at 0.
                        finalizeToolCallBatch(m_streamingToolCalls[convId]);
                        Message &pm = m_pendingMessages[convId];

                        if (pm.content.isEmpty())
                            pm.content = ThinkingSectionParser::startToken();

                        pm.content += reasoningAdded;
                        emit pendingMessageChanged(pm);
                    }
                }

                if (delta.contains("content")) {
                    QString added = delta["content"].toString();
                    if (!added.isEmpty()) {
                        finalizeToolCallBatch(m_streamingToolCalls[convId]);
                        Message &pm = m_pendingMessages[convId];
                        if (!pm.haveContent
                            && pm.content.startsWith(ThinkingSectionParser::startToken())) {
                            pm.content += ThinkingSectionParser::endToken();
                            pm.haveContent = true;
                        }
                        pm.content += added;
                        emit pendingMessageChanged(pm);
                    }
                }

                for (const QJsonValue &choiceVal : choices) {
                    const QJsonObject &choice = choiceVal.toObject();
                    const QJsonObject &delta = choice["delta"].toObject();
                    if (!delta.contains("tool_calls"))
                        continue;

                    Message &pm = m_pendingMessages[convId];
                    if (!pm.haveContent
                        && pm.content.startsWith(ThinkingSectionParser::startToken())) {
                        pm.content += ThinkingSectionParser::endToken();
                        pm.haveContent = true;
                    }

                    mergeToolCallDeltas(m_streamingToolCalls[convId],
                                        delta["tool_calls"].toArray(),
                                        &pm.extra);

                    // Streaming preview of the call currently being
                    // streamed (the last named slot that is not committed
                    // yet; fall back to the most recent named call).
                    const StreamingToolCalls &st = m_streamingToolCalls[convId];
                    for (int i = st.calls.size() - 1; i >= 0; --i) {
                        const ToolCall &tool = st.calls.at(i);
                        if (tool.name.isEmpty() || st.done.contains(i))
                            continue;
                        pm.toolCallInProgress = tool.name;
                        pm.toolCallPreview.clear();
                        if (!m_streamingTools.contains(tool.name))
                            m_streamingTools.insert(tool.name,
                                                    ToolFactory::instance().create(tool.name));
                        const auto it = m_streamingTools.find(tool.name);
                        if (it != m_streamingTools.end() && it.value())
                            pm.toolCallPreview = it.value()->streamingSummary(tool.arguments);
                        break;
                    }

                    emit pendingMessageChanged(pm);
                }
            }
            onChunk(-1); // UI scroll-to-bottom
        },
        [this, convId](const QString &err) {
            // Never delete (or abort) the reply here: a reply deleted while running never emits
            // finished(), which would leave the conversation "generating" forever.
            qCWarning(llamaChatNetwork) << "SSE stream error:" << err;
            if (m_streamStatus.contains(convId) && m_streamStatus[convId].error.isEmpty())
                m_streamStatus[convId].error = err;
            if (isContextOverflowError(err) && m_pendingMessages.contains(convId))
                m_pendingMessages[convId].overflowError = true;
        });

    // Connected after readSSEStream(): its finished() handler flushes the
    // last buffered event first.
    QObject::connect(reply, &QNetworkReply::finished, [this, convId, reply, onChunk] {
        reply->deleteLater();
        m_abortControllers.remove(convId);

        if (!m_pendingMessages.contains(convId))
            return; // already handled (should not happen)

        Message pm = m_pendingMessages.take(convId);

        // Turn duration: the timestamp is taken when the request goes out,
        // so stopped and failed turns keep their partial time.
        pm.timings.turn_ms = QDateTime::currentMSecsSinceEpoch() - pm.timestamp;

        const StreamingToolCalls streaming = m_streamingToolCalls.take(convId);
        StreamStatus status = m_streamStatus.take(convId);

        // Stopped by the user (stopGenerating() / a deleted conversation):
        // abort() emits finished() synchronously with OperationCanceledError.
        const bool stopped = status.stopped
                || reply->error() == QNetworkReply::OperationCanceledError;

        // The in-flight turn was a handoff document (see handoffConversation()); the flag is
        // kept for tool-call turns so the continuation comes from the document, not a tool turn.
        const bool isHandoffTurn = m_handoffTurns.contains(convId);

        // HTTP / transport error.  The JSON error body of a non-streamed
        // 4xx/5xx reply is normally handed over by readSSEStream() as an
        // error chunk already; whatever is left is parsed here.
        if (!stopped && reply->error() != QNetworkReply::NoError) {
            const QByteArray body = reply->readAll().trimmed();
            if (status.error.isEmpty() && !body.isEmpty()) {
                QJsonObject errObj;
                status.error = parseJsonObject(body, &errObj)
                        ? errorMessageFromJson(errObj)
                        : QString::fromUtf8(body.left(500));
            }
            if (status.error.isEmpty())
                status.error = reply->errorString();
            if (isContextOverflowError(status.error))
                pm.overflowError = true;
        }

        // Context overflow: drop the assistant message (including any partial content) and end
        // the turn with a visible error.
        if (pm.overflowError && !stopped) {
            QString overflowText;
            QString advice;
            if (isHandoffTurn) {
                // The handoff turn itself overflowed: drop the exchange and state, or the next
                // turn would be treated as a handoff and continue from a regular message.
                const HandoffTurn handoff = m_handoffTurns.take(convId);
                if (m_storage->deleteMessageBranch(handoff.promptId))
                    m_storage->setCurrentNode(convId, handoff.leafId);
                    emit messageDeleted(convId);
                pm.parent = handoff.leafId;
                overflowText = Tr::tr(
                    "The conversation is too long to hand off: the history plus the "
                    "handoff document no longer fit the model's context window.");
                advice = Tr::tr("Switch to a model with a larger context or start a new conversation.");
            } else {
                // A conversation this long is continued by the handoff:
                // it fires at the threshold, before the overflow.
                overflowText = Tr::tr(
                    "The conversation no longer fits the model's context window.");
                advice = Tr::tr("Enable \"Automatically continue in a new conversation\" in the "
                                 "Llama settings to hand the work over to a new conversation "
                                 "before the context window fills up.");
            }
            if (!pm.content.trimmed().isEmpty())
                qCWarning(llamaChatNetwork)
                    << "Context overflow in" << convId << "- dropping the partial "
                    << "reply (" << pm.content.size() << " chars).";
            pm.content.clear();
            pm.haveContent = false;

            if (!status.error.isEmpty())
                overflowText += QStringLiteral(" (%1)").arg(status.error);
            overflowText += QLatin1Char(' ') + advice;
            failTurn(pm, overflowText);
            return;
        }

        // A stopped or failed turn ends here: its tool calls are neither
        // executed nor stored, so the history never carries a tool call
        // without a matching tool result.
        const bool failed = !stopped && !status.error.isEmpty();
        if (stopped || failed) {
            removeToolCalls(pm.extra);
        } else {
            // Calls whose arguments never parsed as strict JSON were not committed during the
            // stream; commit them now, so the result is repaired or reported instead of dropped.
            for (int i = 0; i < streaming.calls.size(); ++i) {
                if (streaming.done.contains(i) || streaming.calls.at(i).name.isEmpty())
                    continue;
                ToolCall tool = streaming.calls.at(i);
                if (tool.id.isEmpty())
                    tool.id = QStringLiteral("tool_%1").arg(i);
                if (tool.arguments.trimmed().isEmpty())
                    tool.arguments = QStringLiteral("{}");
                commitToolCall(&pm.extra, tool, i);
            }
        }

        // The model's answer without the thinking section (before any
        // note is added).
        QString answer = pm.content;
        if (answer.startsWith(ThinkingSectionParser::startToken())) {
            const int end = answer.indexOf(ThinkingSectionParser::endToken());
            answer = end < 0 ? QString()
                             : answer.mid(end + ThinkingSectionParser::endToken().size());
        }
        const bool hasToolCalls = std::any_of(pm.extra.cbegin(),
                                              pm.extra.cend(),
                                              [](const QVariantMap &e) {
                                                  return e.contains("tool_calls");
                                              });

        // Tell the user why the turn ended when it did not end normally.
        if (failed) {
            appendNoteToMessage(pm, errorNote(status.error));
        } else if (!stopped && status.finishReason == QLatin1String("length")) {
            appendNoteToMessage(pm,
                                Tr::tr("**Note:** The reply was truncated: the model "
                                       "reached the maximum number of output tokens."));
        } else if (!stopped && !hasToolCalls && answer.trimmed().isEmpty()) {
            appendNoteToMessage(pm, Tr::tr("**Note:** The model ended its turn without an answer."));
        }

        m_storage->appendMsg(pm, pm.parent);

        const bool isTaskConversation = m_taskConversations.contains(convId);

        if (pm.role == "assistant") {
            auto msgs = m_storage->getMessages(convId);
            const bool doSummarization = msgs.size() == 3 && !isTaskConversation;
            bool haveToolExecution = false;
            bool toolsWereRun = false;

            // Collect the tool calls committed during the stream (each is a
            // single-entry "tool_calls" extra, in call order).
            QVector<ToolCall> tools;
            for (const QVariantMap &e : pm.extra) {
                if (!e.contains("tool_calls"))
                    continue;
                QJsonArray array = e["tool_calls"].toJsonArray();
                for (const QJsonValue &v : array) {
                    QJsonObject obj = v.toObject();
                    ToolCall tool;
                    tool.id = obj["id"].toString();
                    obj = obj["function"].toObject();
                    tool.name = obj["name"].toString();
                    tool.arguments = obj["arguments"].toString();
                    tools.append(tool);
                }
            }
            if (!tools.isEmpty()) {
                // Store the "tool_calls" into the database
                m_storage->updateMessageExtra(pm, pm.extra);

                // Runaway guard (configurable, 0 = off): after a long streak of tool-only turns
                // the calls are not executed but reported as failed; task conversations are exempt.
                const int maxToolTurns = settings().maxToolTurns();
                const int turns = m_consecutiveToolTurns.value(convId) + 1;
                if (!isTaskConversation && maxToolTurns > 0 && turns > maxToolTurns) {
                    m_consecutiveToolTurns.insert(convId, 0);
                    qint64 lastTool = 0;
                    for (const ToolCall &tool : tools) {
                        lastTool = appendFailedToolResult(
                            pm, tool,
                            QStringLiteral("Tool loop limit reached (%1 "
                                           "consecutive tool turns). Stop calling "
                                           "tools and provide your final answer "
                                           "now.")
                                .arg(maxToolTurns));
                    }
                    // Mid-run steering: queued user messages join the next
                    // request.
                    generateMessage(convId, flushSteeringQueue(convId, lastTool), [](qint64) {});
                } else {
                    m_consecutiveToolTurns.insert(convId, turns);
                    // Parallel tool calls: the next turn is requested only once all results are
                    // in - each finished tool would otherwise trigger its own request, dropped by
                    // the isGenerating() guard.
                    auto batch = std::make_shared<ToolBatch>();
                    batch->remaining = tools.size();
                    for (const ToolCall &tool : tools) {
                        executeToolAndSendResult(convId, pm, tool, [](qint64) {}, batch);
                    }
                    toolsWereRun = true;
                }
                haveToolExecution = true;
            }

            if (!haveToolExecution)
                m_consecutiveToolTurns.remove(convId);

            if (doSummarization && settings().autoTitle.value()) { // first assistant reply
                summarizeConversationTitle(convId, pm.id, [this, convId](const QString &title) {
                    auto [thinking, shortTitle] = ThinkingSectionParser::parseThinkingSection(title);
                    renameConversation(convId, shortTitle);
                });
            }

            // The auto-handoff threshold is checked for every assistant turn, not only tool-free
            // ones, so it can fire mid tool loop; handoff turns and sub-agents never trigger it.
            bool handoffThresholdExceeded = false;
            if (!isHandoffTurn && !isTaskConversation
                    && settings().autoHandoff.value()) {
                const auto &t = pm.timings;
                int usedTokens = int(t.cache_n + t.prompt_n + t.predicted_n);
                if (usedTokens <= 0)
                    usedTokens = pm.promptProgress.total;
                const int maxCtx = serverProps().n_ctx;
                const int threshold = settings().handoffThreshold();
                handoffThresholdExceeded = maxCtx > 0
                        && qint64(usedTokens) * 100 > qint64(maxCtx) * threshold;
            }

            if (!haveToolExecution) {
                // Mid-run steering: queued messages keep the loop alive - unless the generation
                // was stopped or failed, in which case the queue waits for the next user action.
                const bool continueLoop = !stopped && !failed && steeringQueueSize(convId) > 0;
                const bool complete = !stopped && !failed
                        && reply->error() == QNetworkReply::NoError
                        && !answer.trimmed().isEmpty();
                if (isHandoffTurn) {
                    m_handoffTurns.remove(convId);
                    // The handoff exchange stays in this conversation in every case; a document
                    // cut at the capped budget still seeds the continuation. Only a stopped,
                    // failed or empty turn gets none (the threshold fires again later).
                    if (complete)
                        createHandoffContinuation(convId, pm.id, answer);
                    if (continueLoop)
                        generateMessage(convId, flushSteeringQueue(convId, pm.id), onChunk);
                } else if (continueLoop)
                    generateMessage(convId, flushSteeringQueue(convId, pm.id), onChunk);
                else if (isTaskConversation) {
                    // The sub-agent reached its final answer (or the stream stopped, failed or
                    // was empty) - hand the result back to the "task" tool in the parent.
                    m_taskConversations.remove(convId);
                    emit taskConversationFinished(convId, pm.content, complete);
                } else if (complete) {
                    // Only suggest follow-ups for complete generations.
                    followUpQuestions(convId,
                                      pm.id,
                                      [this, convId, leafNodeId = pm.id](const QStringList &questions) {
                                          emit followUpQuestionsReceived(convId, leafNodeId, questions);
                                      });
                }

                // Auto-handoff at a quiet point (no in-flight tool calls, the reply would end);
                // skipped when the loop continues - the next turn is checked the same way.
                if (handoffThresholdExceeded && !continueLoop)
                    handoffConversation(convId, pm.id);
            } else if (toolsWereRun && handoffThresholdExceeded) {
                // Tool-call turn: the handoff is deferred to the end of the
                // current tool batch (executeToolAndSendResult()), instead
                // of the model getting another turn.
                m_handoffPending.insert(convId);
            }
        }
    });
}

qint64 ChatManager::appendFailedToolResult(const Message &assistantMsg, const ToolCall &tool,
                                           const QString &content)
{
    Message toolMsg = createToolMessage(assistantMsg, tool.id);
    QJsonObject toolJsonMsg;
    toolJsonMsg["role"] = "tool";
    toolJsonMsg["tool_call_id"] = tool.id;
    toolJsonMsg["name"] = tool.name;
    toolJsonMsg["content"] = content;
    QVariantMap toolResultExtra;
    toolResultExtra["tool_result"] = toolJsonMsg;
    toolResultExtra["tool_status"] = QStringLiteral("failed");
    toolMsg.extra << toolResultExtra;
    m_storage->appendMsg(toolMsg, assistantMsg.id);
    return toolMsg.id;
}

qint64 ChatManager::appendUserMessage(const QString &convId, qint64 parentNodeId,
                                      const QString &content)
{
    Message userMsg;
    userMsg.convId = convId;
    userMsg.type = "text";
    userMsg.timestamp = QDateTime::currentMSecsSinceEpoch();
    userMsg.role = "user";
    userMsg.content = content;
    userMsg.parent = parentNodeId;
    userMsg.children.clear();
    m_storage->appendMsg(userMsg, parentNodeId);
    return userMsg.id;
}

void ChatManager::continueFromLeaf(const QString &convId, qint64 leafId,
                                   const std::function<void(qint64)> &onChunk)
{
    // The context threshold was exceeded on this turn: hand the conversation over instead of
    // the model getting another turn (fall back when the handoff did not start).
    if (m_handoffPending.remove(convId) && handoffConversation(convId, leafId))
        return;
    // Mid-run steering: user messages queued while the tools ran join the next request.
    generateMessage(convId, flushSteeringQueue(convId, leafId), onChunk);
}

qint64 ChatManager::appendPendingLoopHint(const QString &convId, qint64 leafId,
                                          const std::shared_ptr<ToolBatch> &batch,
                                          const std::function<void(qint64)> &onChunk)
{
    // Append a hint stashed by a loop-detected sibling of the batch, if any.
    if (batch && !batch->loopHint.isEmpty()) {
        leafId = appendUserMessage(convId, leafId, batch->loopHint);
        onChunk(leafId);
    }
    return leafId;
}

// The loop judge is consulted only on near-duplicate clusters; its verdict gates the *next*
// calls. A bare argmax is not enough - "stuck" must also carry a minimum probability.
static constexpr double kLoopJudgeStuckProbability = 0.6;
// A "stuck" verdict is disarmed after this many skipped near-duplicate calls and the judge is
// consulted again, so one false verdict cannot suppress calls for the whole conversation.
static constexpr int kMaxStuckSkips = 3;

QString ChatManager::loopJudgeStateText(const QString &convId) const
{
    // The recent calls, summarized: name + arguments with newlines collapsed and a length
    // cap (the decision checkpoints have a 512-token context).
    static constexpr int kMaxCalls = 6;
    static constexpr int kMaxArgChars = 150;
    QString text;
    const auto it = m_toolCallLoopDetectors.constFind(convId);
    if (it != m_toolCallLoopDetectors.cend()) {
        const QStringList recent = it->recentCalls();
        int n = 0;
        for (int i = qMax(0, recent.size() - kMaxCalls); i < recent.size(); ++i) {
            const QString &sig = recent.at(i);
            const int nl = sig.indexOf(QLatin1Char('\n'));
            const QString name = nl == -1 ? sig : sig.left(nl);
            QString args = nl == -1 ? QString() : sig.mid(nl + 1);
            args.replace(QLatin1Char('\n'), QLatin1Char(' '));
            if (args.size() > kMaxArgChars)
                args = args.left(kMaxArgChars) + QStringLiteral("...");
            text += QStringLiteral("call %1: %2 %3\n").arg(++n).arg(name, args);
        }
    }
    return QStringLiteral("The coding agent issued these tool calls in a row:\n") + text;
}

void ChatManager::startLoopJudgeQuery(const QString &convId, int clusterAtQuery)
{
    LoopJudgeState &judge = m_loopJudgeStates[convId];
    // Defensive: never overwrite the reply pointer without dropping it first, or its
    // finished() handler (which compares pointers) would apply the stale verdict.
    if (judge.reply) {
        QNetworkReply *old = judge.reply;
        judge.reply = nullptr;
        old->abort(); // delivers finished() synchronously; the handler drops the verdict
    }
    judge.pending = true;

    const QString prompt = settings().loopJudgePrompt.value().trimmed();
    QJsonObject looping;
    looping["type"] = QStringLiteral("choice");
    looping["instructions"] = prompt.isEmpty() ? defaultLoopJudgePrompt() : prompt;
    QJsonObject criteria;
    // Not translatable: the criteria are part of the decision schema the small
    // model scores against, and decision models do not handle many languages.
    criteria["progress"] = QStringLiteral("yes, the calls explore or change something different each time");
    criteria["stuck"] = QStringLiteral("no, the agent keeps doing the same thing");
    looping["criteria"] = criteria;

    QJsonObject payload;
    payload["model"] = settings().loopJudgeModel.value();
    payload["state"] = loopJudgeStateText(convId);
    payload["questions"] = QJsonObject{{QStringLiteral("looping"), looping}};

    QNetworkRequest req(QUrl(settings().chatEndpoint.value() + "/v1/systemone"));
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    req.setTransferTimeout(10000);
    if (!settings().chatApiKey.value().isEmpty())
        req.setRawHeader("Authorization", ("Bearer " + settings().chatApiKey.value()).toUtf8());

    QNetworkReply *reply = m_network.post(req, QJsonDocument(payload).toJson());
    judge.reply = reply;

    connect(reply, &QNetworkReply::finished, [this, reply, convId, clusterAtQuery]() {
        reply->deleteLater();
        // The state may have been reset meanwhile (user message, replace, stop) - or a
        // newer query is in flight: drop the verdict.
        const auto it = m_loopJudgeStates.constFind(convId);
        if (it == m_loopJudgeStates.cend() || it->reply != reply)
            return;
        LoopJudgeState &judge = m_loopJudgeStates[convId];
        judge.pending = false;
        judge.reply = nullptr;

        QString choice;
        double stuckProbability = 0.0;
        if (reply->error() == QNetworkReply::NoError) {
            const QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
            const QJsonObject answer = doc.object().value("answers").toObject()
                                               .value("looping").toObject();
            choice = answer.value("choice").toString();
            stuckProbability = answer.value("probabilities").toObject()
                                       .value("stuck").toDouble();
        }
        if (choice.isEmpty()) {
            // Judge unreachable or malformed answer: fail open; the next query needs the
            // cluster to grow another fuzzyRepeatLimit (+1) calls.
            qCWarning(llamaChatTools) << "Loop judge query failed:" << reply->errorString();
            judge.progressJudgedUpTo = clusterAtQuery + 1;
            return;
        }
        if (choice == QLatin1String("stuck") && stuckProbability >= kLoopJudgeStuckProbability) {
            judge.stuck = true;
            judge.stuckSkips = 0;
            qCInfo(llamaChatTools) << "Loop judge: stuck (p(stuck)=" << stuckProbability
                                   << ") in conversation" << convId;
        } else {
            judge.progressJudgedUpTo = clusterAtQuery;
            qCInfo(llamaChatTools) << "Loop judge: progress (p(stuck)=" << stuckProbability
                                   << ") in conversation" << convId;
        }
    });
}

void ChatManager::cancelLoopJudge(const QString &convId)
{
    const auto it = m_loopJudgeStates.find(convId);
    if (it == m_loopJudgeStates.end())
        return;
    QNetworkReply *reply = it->reply;
    m_loopJudgeStates.erase(it);
    // abort() delivers finished(), whose handler drops the verdict (the state is
    // already gone) and deletes the reply.
    if (reply)
        reply->abort();
}

void ChatManager::executeToolAndSendResult(const QString &convId,
                                           const Message &assistantMsg,
                                           const ToolCall &tool,
                                           std::function<void(qint64)> onChunk,
                                           std::shared_ptr<ToolBatch> batch)
{
    // Append a synthetic "failed" tool-result and continue the conversation,
    // so the model gets another turn to react (and retry) instead of the
    // conversation dying on a tool error.
    auto sendFailedToolResult = [this, convId, &assistantMsg, &tool, onChunk,
                                 batch](const QString &content) {
        const qint64 toolMsgId = appendFailedToolResult(assistantMsg, tool, content);
        onChunk(toolMsgId);
        if (batch && --batch->remaining > 0)
            return; // sibling tool calls of the same message are still running
        continueFromLeaf(convId, appendPendingLoopHint(convId, toolMsgId, batch, onChunk), onChunk);
    };

    // Check whether the requested tool is enabled.
    if (!isToolEnabled(tool.name)) {
        qCWarning(llamaChatTools) << "Tool" << tool.name
                                  << "was called but is disabled - skipping.";
        sendFailedToolResult(QStringLiteral("Tool disabled"));
        return;
    }

    // Task (sub-agent) conversations may only use their whitelisted tools -
    // the payload advertises just those, but a model can still call any
    // tool by name - and never "task" itself (no sub-agent recursion).
    if (const auto it = m_taskConfigs.constFind(convId); it != m_taskConfigs.constEnd()) {
        const bool recursion = tool.name == QLatin1String("task");
        if (recursion || (!it->allowedTools.isEmpty() && !it->allowedTools.contains(tool.name))) {
            qCWarning(llamaChatTools) << "Tool" << tool.name
                                      << "is not available in task conversation" << convId;
            sendFailedToolResult(
                QStringLiteral("Tool \"%1\" is not available in this task. Use only the "
                               "tools you were given.")
                    .arg(tool.name));
            return;
        }
    }

    // Repeated-call loop detection: an identical call within a short window means the model
    // is stuck - flag it instead of running it (parallel duplicates in one batch too).
    const QString signature = toolCallSignature(tool.name, tool.arguments);
    ToolCallLoopDetector &detector = m_toolCallLoopDetectors[convId];
    const int occurrence = detector.record(signature);

    // Skips a flagged call and gives the model a hint as a *user* message - small models
    // talk past a tool result - while the call still needs a result; the detector stays set.
    auto tripLoopStop = [this, convId, &assistantMsg, onChunk, batch](
                                const ToolCall &tool, const QString &hint) {
        const qint64 toolMsgId = appendFailedToolResult(assistantMsg, tool,
                                                        QStringLiteral("Tool call skipped: loop detected."));
        onChunk(toolMsgId);
        if (batch) {
            // This path is synchronous, so a still-running sibling would finish last and the
            // hint would never be appended; the last finisher continues from it instead.
            // (Two loop-detected calls in one batch keep the first hint.)
            if (batch->loopHint.isEmpty())
                batch->loopHint = hint;
            if (--batch->remaining > 0)
                return;
        }
        const qint64 userMsgId = appendUserMessage(convId, toolMsgId, batch ? batch->loopHint : hint);
        onChunk(userMsgId);
        continueFromLeaf(convId, userMsgId, onChunk);
    };

    if (occurrence >= detector.repeatLimit()) {
        tripLoopStop(tool, Tr::tr("Loop detected: this exact tool call (%1) has now been issued "
                                  "%2 times with identical arguments in this conversation. You "
                                  "appear to be stuck - repeating it will not change the result. "
                                  "Try a different approach, or provide your final answer.")
                               .arg(tool.name)
                               .arg(occurrence));
        return;
    }

    QJsonParseError err;
    QJsonDocument doc = QJsonDocument::fromJson(tool.arguments.toUtf8(), &err);
    if (err.error != QJsonParseError::NoError) {
        // Small models often emit raw control characters (real newlines in a
        // command/content string) or invalid escapes - try a string-literal
        // repair before giving up.
        const QString repaired = repairJson(tool.arguments);
        if (repaired != tool.arguments)
            doc = QJsonDocument::fromJson(repaired.toUtf8(), &err);
    }
    if (err.error != QJsonParseError::NoError) {
        qCWarning(llamaChatTools)
            << "Tool args JSON malformed:" << err.errorString() << tool.arguments.toUtf8();
        sendFailedToolResult(
            QStringLiteral("Tool arguments were not valid JSON (%1). Call the tool "
                           "again with valid JSON arguments.")
                .arg(err.errorString()));
        return;
    }

    // Near-duplicate loop detection: when a decision model is configured, a cluster of
    // fuzzyRepeatLimit() near-identical well-formed calls asks it (in parallel) if the agent
    // is stuck (malformed ones are still recorded in the detector window above).
    if (!settings().loopJudgeModel.value().isEmpty()) {
        const int cluster = detector.clusterSize(signature);
        LoopJudgeState &judge = m_loopJudgeStates[convId];
        // The repeat-limit floor also covers a cluster that shrank via window eviction since
        // the verdict armed: below it, the model has moved on to other calls.
        if (judge.stuck && cluster >= detector.repeatLimit()) {
            if (judge.stuckSkips >= kMaxStuckSkips) {
                // The verdict has skipped its bounded number of calls: disarm it and let the
                // judge be consulted again, in case the model has since made progress.
                judge.stuck = false;
                judge.stuckSkips = 0;
                judge.progressJudgedUpTo = 0;
                qCInfo(llamaChatTools) << "Loop judge: verdict disarmed after"
                                       << kMaxStuckSkips << "skips in conversation" << convId;
            } else {
                ++judge.stuckSkips;
                tripLoopStop(tool, Tr::tr("Loop detected: you keep re-issuing substantially the same "
                                          "tool call (%1) with only trivial differences, and a review "
                                          "of your recent calls confirmed you are stuck - repeating it "
                                          "will not change the result. Try a different approach, or "
                                          "provide your final answer.")
                                       .arg(tool.name));
                return;
            }
        }
        if (cluster >= detector.fuzzyRepeatLimit()
            && cluster >= judge.progressJudgedUpTo + detector.fuzzyRepeatLimit()
            && !judge.pending)
            startLoopJudgeQuery(convId, cluster);
    }

    qCInfo(llamaChatTools).noquote() << "Calling tool:" << tool.name << "with arguments:\n"
                                     << tool.arguments;

    std::shared_ptr<Tool> realTool = ToolFactory::instance().create(tool.name);
    if (!realTool) {
        qCWarning(llamaChatTools) << "Unsupported tool:" << tool.name;
        sendFailedToolResult(QStringLiteral("Unknown tool: %1").arg(tool.name));
        return;
    }
    realTool->setConversationId(convId);

    // Register the tool so stopGenerating() can abort it (Escape) while it
    // runs; unregistered in toolFinished below.
    m_activeTools[convId].append(realTool);

    Message toolMsg = createToolMessage(assistantMsg, tool.id);

    // The tool runs asynchronously - keep the conversation busy (spinner
    // spinning, no new messages accepted) until it has reported back.
    m_runningTools[convId]++;

    m_storage->appendMsg(toolMsg, assistantMsg.id);
    onChunk(toolMsg.id);

    // Tools that report live output (bash) show the current output tail in
    // the running tool bubble; it is persisted at most every
    // kLiveOutputIntervalMs and dropped again when the result arrives.
    static constexpr int kLiveOutputIntervalMs = 400;
    auto sharedMsg = std::make_shared<Message>(toolMsg);
    auto lastLiveUpdate = std::make_shared<qint64>(0);
    auto publishLiveOutput = [this, sharedMsg, lastLiveUpdate](const QString &tail) {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (now - *lastLiveUpdate < kLiveOutputIntervalMs)
            return;
        *lastLiveUpdate = now;

        auto extra = sharedMsg->extra;
        for (auto &e : extra)
            e.remove(QStringLiteral("tool_live_output"));
        QVariantMap live;
        live[QStringLiteral("tool_live_output")] = tail;
        extra << live;
        sharedMsg->extra = extra;
        // Storage emits messageExtraUpdated, which the chat view follows.
        m_storage->updateMessageExtra(*sharedMsg, extra);
    };

    auto toolFinished = [this, convId, sharedMsg, realTool, tool, onChunk,
                          batch](const QString &toolOutput, bool ok) mutable {
        QJsonObject toolJsonMsg;
        toolJsonMsg["role"] = "tool";
        toolJsonMsg["tool_call_id"] = tool.id;
        toolJsonMsg["name"] = tool.name;
        // An image attachment (read_file on an image) travels as content
        // parts - text plus image_url - which llama-server tokenizes for
        // vision models.
        QString toolText = toolOutput;
        QString dataUrl;
        if (splitToolResultImage(toolOutput, toolText, dataUrl)) {
            QJsonArray parts;
            QJsonObject textPart;
            textPart["type"] = QStringLiteral("text");
            textPart["text"] = toolText;
            parts.append(textPart);
            QJsonObject imagePart;
            imagePart["type"] = QStringLiteral("image_url");
            imagePart["image_url"] = QJsonObject{{"url", dataUrl}};
            parts.append(imagePart);
            toolJsonMsg["content"] = parts;
        } else {
            toolJsonMsg["content"] = toolOutput;
        }
        QVariantMap toolResultExtra;
        toolResultExtra["tool_result"] = toolJsonMsg;
        toolResultExtra["tool_status"] = ok ? QStringLiteral("success") : "failed";

        Message &toolMsg = *sharedMsg;
        for (auto &e : toolMsg.extra)
            e.remove(QStringLiteral("tool_live_output"));
        toolMsg.extra << toolResultExtra;
        m_storage->updateMessageExtra(toolMsg, toolMsg.extra);

        if (m_runningTools.value(convId) > 0)
            --m_runningTools[convId];
        if (auto it = m_activeTools.find(convId); it != m_activeTools.end())
            it->removeAll(realTool);

        // Generate the assistant reply only once every tool call of the
        // message has reported back; the request then carries all results.
        if (batch && --batch->remaining > 0)
            return;

        // The user pressed Escape while the tool ran: end the turn here instead of handing the
        // failed result to the model; the last reporting sibling tool clears the flag.
        if (m_stopRequested.contains(convId)) {
            m_stopRequested.remove(convId);
            // The handoff was deferred to the end of this batch, but the
            // conversation is stopped: drop the flag, or it would leak into
            // the next turn.
            m_handoffPending.remove(convId);
            // A stopped task conversation must still report to the "task" tool in its parent, or
            // the parent would stay busy forever (its stop flag clears only when the tool reports).
            if (m_taskConversations.remove(convId))
                emit taskConversationFinished(convId, {}, false);
            return;
        }
        // Append a hint stashed by a loop-detected sibling, then continue from there.
        continueFromLeaf(convId, appendPendingLoopHint(convId, toolMsg.id, batch, onChunk), onChunk);
    };

    if (realTool->supportsLiveOutput())
        realTool->runLive(doc.object(), publishLiveOutput, std::move(toolFinished));
    else
        realTool->run(doc.object(), std::move(toolFinished));
}

bool ChatManager::conversationExists(const QString &convId)
{
    // getOneConversation() returns a default-constructed Conversation (empty
    // id) when the conversation is unknown.
    return m_storage->getOneConversation(convId).id == convId;
}

bool ChatManager::isTaskConversationRunning(const QString &convId) const
{
    if (!m_taskConversations.contains(convId))
        return false;
    // The same "busy" condition stopGenerating() checks: a pending message or a tool that has
    // not reported back yet - true for the sub-agent's whole run (the loop never goes quiet).
    return m_pendingMessages.contains(convId) || m_runningTools.value(convId) > 0;
}

void ChatManager::deleteConversation(const QString &convId)
{
    // Stop the running stream (abort() finishes it synchronously) and the
    // running tools first, so nothing continues the deleted conversation.
    stopGenerating(convId);

    // A task conversation deleted while its sub-agent is still running must
    // fail the waiting "task" tool in the parent conversation.
    if (m_taskConversations.contains(convId)) {
        m_taskConversations.remove(convId);
        emit taskConversationFinished(convId, {}, false);
    }
    m_taskConfigs.remove(convId);
    m_streamingToolCalls.remove(convId);
    m_streamStatus.remove(convId);
    m_abortControllers.remove(convId);
    m_consecutiveToolTurns.remove(convId);
    m_toolCallLoopDetectors.remove(convId);
    cancelLoopJudge(convId);
    m_activeTools.remove(convId);
    // Tools that are still winding down after abort() must find the stop
    // flag when they report back, or they would start a new turn in the
    // deleted conversation; the last one clears it.
    if (m_runningTools.value(convId) == 0)
        m_stopRequested.remove(convId);
    m_steeringQueue.remove(convId);
    m_handoffTurns.remove(convId);
    m_handoffPending.remove(convId);
    m_lastHandoffLeaf.remove(convId);

    m_storage->deleteConversation(convId);
}

QString sanitizeConversationName(const QString &name)
{
    QString out;
    out.reserve(name.size());
    for (int i = 0; i < name.size(); ++i) {
        const QChar ch = name.at(i);
        // Keep surrogate pairs (e.g. emojis) intact - the individual halves
        // are not "printable" on their own and would be dropped.
        if (ch.isHighSurrogate() && i + 1 < name.size()
                && name.at(i + 1).isLowSurrogate()) {
            out += ch;
            out += name.at(i + 1);
            ++i;
            continue;
        }
        // Newlines, tabs and other control characters would make the document
        // name span multiple lines in the editor tab and the document list, so
        // flatten them to plain spaces.
        if (ch.isSpace() || !ch.isPrint())
            out += QLatin1Char(' ');
        else
            out += ch;
    }
    out = out.simplified();
    const int maxLen = 80;
    if (out.size() > maxLen) {
        int cut = out.lastIndexOf(QLatin1Char(' '), maxLen);
        if (cut < maxLen / 2)
            cut = maxLen;
        out = out.left(cut).trimmed() + QStringLiteral("...");
    }
    return out;
}

void ChatManager::renameConversation(const QString &convId, const QString &name)
{
    const QString sanitized = sanitizeConversationName(name);
    if (sanitized.isEmpty())
        return;

    m_storage->renameConversation(convId, sanitized);
}

void ChatManager::deleteMessageBranch(const QString &convId, qint64 msgId)
{
    // The branch the queued steering messages were aimed at may be gone.
    if (m_steeringQueue.contains(convId)) {
        m_steeringQueue.remove(convId);
        emit steeringQueueChanged(convId, 0);
    }

    if (m_storage->deleteMessageBranch(msgId))
        emit messageDeleted(convId);
}

QPair<int, int> ChatManager::getBranchStats(const QString &convId, qint64 msgId) const
{
    QPair<int, int> stats{0, 0};
    int &userMessages = stats.first;
    int &assistantMessages = stats.second;

    QVector<Message> allMessages = m_storage->getMessages(convId);

    // Map for quick lookup
    QHash<qint64, Message> map;
    for (const auto &m : std::as_const(allMessages)) {
        map.insert(m.id, m);
    }

    if (!map.contains(msgId))
        return stats;

    // Traverse the branch using a stack (DFS)
    QVector<qint64> stack;
    stack.push_back(msgId);

    while (!stack.isEmpty()) {
        qint64 currentId = stack.takeLast();
        if (!map.contains(currentId))
            continue;

        const Message &m = map[currentId];
        if (m.role == "user") {
            ++userMessages;
        } else {
            ++assistantMessages;
        }

        // Add children to stack to continue traversal
        for (qint64 childId : m.children) {
            stack.push_back(childId);
        }
    }

    return stats;
}

} // namespace LlamaCpp
