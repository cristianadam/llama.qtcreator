#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <QVariantMap>

#include <memory>

#include "llamatypes.h"
#include "tools/tool_utils.h"

namespace Core {
class IDocument;
class IEditor;
}

namespace LlamaCpp {

class Storage;
class Tool;

//! Sanitizes a model-generated conversation name for use as a document name.
QString sanitizeConversationName(const QString &name);

struct ToolCall
{
    QString name;      // e.g. "python"
    QString arguments; // the JSON string that is being streamed
    QString id;        // tool-call identifier
};

//! State shared by the tool calls of one assistant message's batch.
struct ToolBatch
{
    int remaining = 0;
    //! Loop-detector hint waiting for the whole batch: appended as a user
    //! message once the last tool call of the batch reports back.
    QString loopHint;
};

//! Tool calls aggregated during a stream; slots are never removed mid-stream (index shift).
struct StreamingToolCalls
{
    QVector<ToolCall> calls;
    QSet<int> done;
    int indexOffset = 0; // rebase for a new batch after interleaved text
    bool openBatch = false;
};

class ChatManager : public QObject
{
    Q_OBJECT
public:
    static ChatManager &instance(); // singleton

    void refreshServerProps();

    bool isGenerating(const QString &convId) const;
    //! Start timestamp of the in-flight turn of \a convId, 0 when idle.
    qint64 pendingTurnStart(const QString &convId) const;
    ViewingChat getViewingChat(const QString &convId) const;
//! Renders a message as Markdown for export; tool messages use a collapsible <details> block.
    static QString messageToMarkdown(const Message &msg);

//! Merges streamed tool-call deltas into state, re-basing the index after interleaved text; valid-JSON calls go to committed.
    static void mergeToolCallDeltas(StreamingToolCalls &state,
                                    const QJsonArray &deltas,
                                    QList<QVariantMap> *committed);
    //! Ends the open tool-call batch: the next batch's indices restart at 0.
    static void finalizeToolCallBatch(StreamingToolCalls &state);

//! Tool results of one batch in the assistant's tool_calls order; unknown ids are appended so none is lost.
    static QList<const Message *> orderedToolResults(
            const QHash<QString, const Message *> &results,
            const QStringList &callOrder);

//! Persists a diagram SVG in the message's extra field; pending messages in memory, committed ones in place.
    void saveDiagramSvg(const LlamaCpp::Message &msg, const QVariantMap &entry);

//! Messages of the branch ending at \a leafNodeId, with parallel tool batches fully expanded.
    static QVector<Message> displayMessagesForLeaf(const QVector<Message> &messages,
                                                   qint64 leafNodeId,
                                                   bool includeRoot);

    void sendMessage(const QString &convId,
                     qint64 leafNodeId,
                     const QString &content,
                     const QList<QVariantMap> &extra,
                     std::function<void(qint64)> onChunk);

    //! Number of user messages queued for \a convId while a reply was being
    //! generated (mid-run steering, see sendMessage()).
    int steeringQueueSize(const QString &convId) const;

    //! The queued steering messages of \a convId, in queue order (for the
    //! "queued messages" popup menu in the chat status bar).
    QStringList steeringQueue(const QString &convId) const;

    //! Removes the queued steering message at \a index from \a convId's
    //! queue ("queued messages" popup menu).
    void removeSteeringMessage(const QString &convId, int index);

    void stopGenerating(const QString &convId);
    void replaceMessageAndGenerate(const QString &convId,
                                   qint64 parentNodeId,
                                   const QString &content,
                                   const QList<QVariantMap> &extra,
                                   std::function<void(qint64)> onChunk);

    LlamaCppServerProps serverProps() const;

    //! True if the current model's chat template looks like it supports
    //! thinking/reasoning control (same heuristics as the llama.cpp web UI).
    bool serverSupportsThinking() const;

//! Thinking levels the model's menu offers: "default", "off", and template-honoured or token-budget levels.
    static QStringList thinkingMenuLevels(const QStringList &templateLevels,
                                          bool supportsThinking);

    //! The stored thinking level as \a menuLevels offers it, "default" when
    //! the menu lacks it (the web UI's resolveReasoningEffort fallback).
    static QString resolveThinkingLevel(const QStringList &menuLevels,
                                        const QString &storedLevel);

//! Adds thinking-level payload params (kwarg, reasoning_effort, or budget); "default" omits all.
    static void addThinkingPayloadParams(QJsonObject &payload,
                                         const LlamaCppServerProps &props,
                                         const QString &storedLevel);

    //! Disables thinking in an auxiliary request (title summary, follow-up suggestions)
    //! the way \a chatTemplate understands it.
    static void addAuxiliaryThinkingParams(QJsonObject &payload,
                                           const QString &chatTemplate);

    //! The thinking levels the active model's menu offers (see
    //! thinkingMenuLevels()).
    QStringList thinkingLevels() const;

    //! The stored thinking level, or "default" when the active model's menu
    //! does not offer it (see resolveThinkingLevel()).
    QString resolvedThinkingLevel() const;

    struct ModelEntry
    {
        QString id;
        QString status; // "loaded"/"loading"/"unloaded"/...; empty in single-model mode
    };

    //! Models reported by the server's /models endpoint.
    QList<ModelEntry> models() const;
    QString selectedModel() const;
    void refreshModels();
    //! True when the FIM endpoint (settings().endpoint) points at the same
    //! host:port as the chat endpoint (settings().chatEndpoint), i.e. the
    //! FIM model is a model of the server this manager talks to.
    static bool fimEndpointIsChatServer();
//! Switches the active model; empty id resets to "no model" unless still in use as FIM/utility.
    void selectModel(const QString &id);

//! True when the "Human Editor" pseudo-model is selected (a human types the reply, no server request).
    bool isHumanEditor() const;

    //! Commits the pending "Human Editor" assistant message with \a content
    //! (the split editor was saved).
    void commitHumanEditorMessage(const QString &convId, const QString &content);

    //! Discards the pending "Human Editor" assistant message (the split
    //! editor was closed without saving / the generation was stopped).
    void abortHumanEditorMessage(const QString &convId);

    //! In-place edit of a stored message's content ("Human Editor" mode):
    //! updates the database and emits Storage::messageContentUpdated.
    void updateMessageContent(const QString &convId, qint64 msgId, const QString &content);

    // "Human Editor" documents: regular text editors opened in a split
    // next to the chat.  Saving the document commits its content as a chat
    // message, closing it without saving aborts a pending reply.

//! Registers a "Human Editor" session; \a msgId > 0 edits a stored message, otherwise a new pending reply.
    void registerHumanEditorSession(Core::IDocument *document,
                                    Core::IEditor *editor,
                                    const QString &convId,
                                    qint64 msgId,
                                    const QString &filePath = {});
    bool isHumanEditorDocument(const Core::IDocument *document) const;
    //! The editor of a registered "Human Editor" session of \a convId (only
    //! pending replies when \a pendingOnly), or nullptr.
    Core::IEditor *humanEditorEditor(const QString &convId, bool pendingOnly = false) const;

    void generateMessage(const QString &convId,
                         qint64 leafNodeId,
                         std::function<void(qint64)> onChunk);

    Conversation currentConversation();
    void setCurrentConversation(const QString &convId);

    Conversation createConversation(const QString &name);

    //! Creates a conversation used by the "task" tool as a sub-agent session.
    //! Unlike createConversation() it does not make the new conversation the
    //! active one, so the UI keeps showing the parent conversation.
    Conversation createTaskConversation(const QString &name);

//! Sets the system prompt and tool whitelist for a task conversation; "task" is never advertised (no recursion).
    void configureTaskConversation(const QString &convId,
                                   const QString &systemPrompt,
                                   const QStringList &allowedTools);

    void deleteConversation(const QString &convId);
    void renameConversation(const QString &convId, const QString &name);
    bool conversationExists(const QString &convId);

//! True when a task conversation is still working; it keeps running in the background after its editor closes.
    bool isTaskConversationRunning(const QString &convId) const;
    void deleteMessageBranch(const QString &convId, qint64 msgId);
    QPair<int,int> getBranchStats(const QString &convId, qint64 msgId) const;

    QList<Conversation> allConversations();

    void summarizeConversationTitle(const QString &convId,
                                    qint64 leafNodeId,
                                    std::function<void(const QString &)> onSuccess);

    void followUpQuestions(const QString &convId,
                           qint64 leafNodeId,
                           std::function<void(const QStringList &)> onSuccess);

//! Appends the handoff prompt and streams the document; on success creates a new conversation from it.
//! Returns true when generation started.
    bool handoffConversation(const QString &convId, qint64 leafNodeId);

    void cancelTitleSummary(const QString &convId);
    void cancelFollowUp(const QString &convId);

    void executeToolAndSendResult(const QString &convId,
                                  const LlamaCpp::Message &msg,
                                  const ToolCall &tool,
                                  std::function<void(qint64)> onChunk,
                                  std::shared_ptr<ToolBatch> batch = nullptr);

    //! Appends a synthetic "failed" tool result for \a tool under \a assistantMsg
    //! and returns the stored message's id.
    qint64 appendFailedToolResult(const LlamaCpp::Message &assistantMsg,
                                  const ToolCall &tool,
                                  const QString &content);
    //! Appends a user message (e.g. the loop-detector hint) under \a parentNodeId
    //! and returns the stored message's id.
    qint64 appendUserMessage(const QString &convId, qint64 parentNodeId, const QString &content);
    //! Continues the conversation from \a leafId: hands it over when the context
    //! threshold was exceeded on this turn, otherwise folds in any queued
    //! steering messages and requests the next assistant reply.
    void continueFromLeaf(const QString &convId, qint64 leafId,
                          const std::function<void(qint64)> &onChunk);
    //! When the last tool call of a batch reports back, a loop-detected sibling
    //! may have stashed its hint in \a batch: append it as a user message under
    //! \a leafId and return the new leaf (\a leafId unchanged when there is no
    //! pending hint or no batch).
    qint64 appendPendingLoopHint(const QString &convId, qint64 leafId,
                                 const std::shared_ptr<ToolBatch> &batch,
                                 const std::function<void(qint64)> &onChunk);

signals:
    void modelsUpdated();

    //! Byte progress of a download the server runs for a model load (the
    //! router's /models/sse download_progress events); \a total is 0 if unknown.
    void modelDownloadProgress(const QString &modelId, qint64 done, qint64 total);

    //! Load progress of a model load ({stages, current, value} from the
    //! router's status_change events); \a value is the active stage's 0..1.
    void modelLoadProgress(const QString &modelId, const QStringList &stages,
                           const QString &current, double value);

    //! The number of queued (steering) user messages of \a convId changed.
    void steeringQueueChanged(const QString &convId, int count);

//! A pending "Human Editor" assistant message exists; the UI should open the split editor.
    void humanEditorReplyReady(const QString &convId);

    //! The pending "Human Editor" assistant message was discarded.
    void humanEditorAborted(const QString &convId);

    // emitted when the active conversation changes - UI can react
    void messageAppended(const LlamaCpp::Message &msg, qint64 pendingId);
    void pendingMessageChanged(const LlamaCpp::Message &msg);

    void conversationCreated(const QString &convId);
    void conversationRenamed(const QString &convId);
    void conversationDeleted(const QString &convId);

//! A task conversation finished; \a ok is false when the stream was aborted or produced no content.
    void taskConversationFinished(const QString &convId, const QString &content, bool ok);

    void serverPropsUpdated();
    void followUpQuestionsReceived(const QString &convId,
                                   qint64 leafNodeId,
                                   const QStringList &quetions);
    void messageExtraUpdated(const LlamaCpp::Message &msg, const QList<QVariantMap> &newExtra);
    void messageDeleted(const QString &convId);

private:
    explicit ChatManager(QObject *parent = nullptr);
    void initServerProps();
    void updateModelPolling();

//! Router mode: fetches the selected model's props from /props?model=<id>; drops the cache when unloaded.
    void refreshModelProps();

    //! Asks the server to load the model (POST /models/load) when it is not
    //! loaded yet; the endpoint returns before loading completes, so the
    //! polling started by updateModelPolling() tracks the progress.
    void requestModelLoad(const QString &id);

    //! Asks the server to unload the model (POST /models/unload).
    void requestModelUnload(const QString &id);

    //! True when \a id is still in use by a setting (the utility model, or
    //! the FIM model when the FIM endpoint is this server), so resetting
    //! the chat selection must not unload it.
    bool isConfiguredModel(const QString &id) const;

    //! Asks the loop judge model (settings().loopJudgeModel) whether recent tool calls show
    //! progress or a stuck loop; runs in parallel, arming the skip for the calls that follow.
    void startLoopJudgeQuery(const QString &convId, int clusterAtQuery);
    //! Drops the conversation's loop-judge state, aborting an in-flight query.
    void cancelLoopJudge(const QString &convId);
    //! The judge's state text: the recent tool calls, oldest first, summarized.
    QString loopJudgeStateText(const QString &convId) const;

    //! Loads the utility, loop-judge and FIM models the server lacks; no-op for already-loaded or foreign-server models.
    void ensureConfiguredModelsLoaded();

//! Router-mode SSE feed (GET /models/sse): keeps m_models live; a reconnect detects a server (re)start.
    void openModelSseFeed();
    void closeModelSseFeed();
    void handleModelSseData(const QByteArray &chunk);
    void applyModelSseEvent(const QJsonObject &envelope);

//! Periodic identity probe for servers without the SSE feed; refreshes props when the model changed.
    void checkServerIdentity();

    QJsonArray normalizeMsgsForAPI(const QVector<Message> &msgs, bool includeTools = true);

    //! Persists the user messages queued for \a convId (mid-run steering) as
    //! a chain of user messages after \a afterId.  Returns the id of the
    //! last persisted message, or \a afterId when the queue is empty.
    qint64 flushSteeringQueue(const QString &convId, qint64 afterId);

    //! Ends a turn that could not produce a reply: commits \a pm (without
    //! tool calls) with a visible error note, and reports the failure to
    //! the waiting "task" tool when \a pm belongs to a task conversation.
    void failTurn(Message pm, const QString &error);

//! Creates the "Continuation of <name>" conversation from the handoff document and opens it in an editor.
    void createHandoffContinuation(const QString &convId,
                                   qint64 handoffLeaf,
                                   const QString &document);

    void sendChatRequest(const QString &convId,
                         const std::function<void(QJsonObject &payload)> &payloadBuilder,
                         std::function<void(qint64)> onChunk);

// Fills payload for auxiliary requests (title, follow-up, handoff): capped budget, thinking off, no user sampling.
    void addAuxiliaryPayloadParams(QJsonObject &payload, int maxTokens,
                                   bool useChatModel = false) const;

    //! Token budget of the handoff document: the part of the context window
    //! the handoff threshold leaves free (e.g. 20% at the default 80%), or a
    //! fixed fallback when the server's context size is unknown.
    int handoffMaxTokens() const;

    // internal state
    Storage *m_storage;
    bool m_showSettings{false};

    QNetworkAccessManager m_network;
    LlamaCppServerProps m_serverProps;
    //! Router mode: the selected model's details from /props?model=<id>
    //! (see refreshModelProps()); serverProps() returns these when they
    //! describe the selected model.
    LlamaCppServerProps m_modelProps;
    QString m_modelPropsId;
    QPointer<QNetworkReply> m_modelPropsReply;

    QList<ModelEntry> m_models;
    QString m_selectedModel;
    //! The selection is intentional (an explicit "no model", or a picked
    //! model the server has not listed yet): the refreshModels() fallback
    //! must not re-pick or drop the selection over that choice.
    bool m_noModelChosen{false};
    QTimer *m_modelPollTimer{nullptr}; // polls /models while a model is loading
    //! The router's /models/sse feed (see openModelSseFeed()); null when the
    //! server is not in router mode or the feed is between connects.
    QPointer<QNetworkReply> m_modelSseReply;
    QByteArray m_modelSseBuffer; // partial SSE record waiting for its blank line
    QString m_modelSseEndpoint; // endpoint the feed is (or was) connected to
    bool m_modelSseWanted{false}; // the server is in router mode
    bool m_modelSseConnected{false}; // the current feed delivered its HTTP 200
    bool m_modelSseRefreshOnReconnect{false}; // the feed broke: refresh when it is back
    //! The server (re)started: load the configured models with the next
    //! model list (the load requests need the list to know the statuses).
    bool m_ensureConfiguredModels{false};
    QTimer m_modelSseReconnectTimer; // single-shot, 1 s (the web UI's reconnect delay)
    QTimer m_serverCheckTimer; // periodic identity probe (no-feed modes)
    QPointer<QNetworkReply> m_identityCheckReply; // a probe still in flight
    QString m_activeConvId;

    QHash<QString, Message> m_pendingMessages;
    //! The in-flight chat stream of each conversation.  Guarded pointers:
    //! the reply deletes itself (deleteLater) when it finishes, so an entry
    //! can outlive it.
    QHash<QString, QPointer<QNetworkReply>> m_abortControllers;
    QHash<QString, QNetworkReply *> m_titleSummaryReplies;
    QHash<QString, QNetworkReply *> m_followUpReplies;
    QHash<QString, StreamingToolCalls> m_streamingToolCalls;

    //! Per-stream bookkeeping the finished handler needs besides the pending
    //! message (kept here: Message is shared with storage and the UI).
    struct StreamStatus
    {
        QString finishReason; // last "finish_reason" reported by the server
        QString error;        // first error reported (SSE error chunk, HTTP error body)
        bool stopped = false; // stopGenerating() aborted the stream
    };
    QHash<QString, StreamStatus> m_streamStatus;
    QHash<QString, std::shared_ptr<LlamaCpp::Tool>> m_streamingTools;

    //! Consecutive tool-call turns per conversation (runaway guard, see the
    //! finished handler in generateMessage()); reset by a user message,
    //! replaceMessageAndGenerate(), or a tool-free assistant turn.
    QHash<QString, int> m_consecutiveToolTurns;

    //! Per-conversation repeated-call loop detectors; reset where m_consecutiveToolTurns is
    //! reset, except on tool-free turns (a narration turn does not mean the model recovered).
    QHash<QString, ToolCallLoopDetector> m_toolCallLoopDetectors;

    //! State of the optional decision-model loop judge (see startLoopJudgeQuery()), one per
    //! conversation; reset where m_toolCallLoopDetectors is reset.
    struct LoopJudgeState
    {
        bool stuck = false;         // a "stuck" verdict: near-duplicates are skipped without re-querying,
                                    // up to kMaxStuckSkips times, then the judge is consulted again
        int stuckSkips = 0;         // near-duplicate calls skipped under the current "stuck" verdict
        int progressJudgedUpTo = 0; // cluster size the last "progress"/failed verdict covers
        bool pending = false;       // a verdict is in flight
        QNetworkReply *reply = nullptr;
    };
    QHash<QString, LoopJudgeState> m_loopJudgeStates;

    //! Number of tools currently executing (per conversation).  Tools run
    //! asynchronously, so a conversation stays "busy" until every in-flight
    //! tool has reported back.
    QHash<QString, int> m_runningTools;

    //! The tool objects currently executing (per conversation), registered
    //! by executeToolAndSendResult().  stopGenerating() calls abort() on
    //! them when the user presses Escape while a tool is running.
    QHash<QString, QVector<std::shared_ptr<Tool>>> m_activeTools;

    //! Conversations where the user asked to stop while tools were running.
    //! When the last in-flight tool of such a conversation reports back, the
    //! conversation ends there instead of the model getting another turn.
    QSet<QString> m_stopRequested;

//! User messages typed mid-run; persisted and handed to the model at the next loop point.
    struct SteeringMessage
    {
        QString content;
        QList<QVariantMap> extra;
    };
    QHash<QString, QList<SteeringMessage>> m_steeringQueue;

//! Conversations whose handoff document is streaming; the finished handler creates the continuation or drops the exchange.
    struct HandoffTurn {
        //! The handoff prompt message appended to the conversation (the
        //! root of the branch that is dropped when the handoff fails).
        qint64 promptId{-1};
        //! The leaf the prompt was appended to (where the error note of a
        //! failed handoff is re-anchored).
        qint64 leafId{-1};
    };
    QHash<QString, HandoffTurn> m_handoffTurns;

//! Last handoff document id per conversation; prevents re-handoff until the branch has grown.
    QHash<QString, qint64> m_lastHandoffLeaf;

//! Conversations whose current tool batch must trigger the auto-handoff once all tools report back.
    QSet<QString> m_handoffPending;

    // Task-conversation (sub-agent) state
    struct TaskConversationConfig
    {
        QString systemPrompt;
        QStringList allowedTools; // empty = every enabled tool
    };
//! Task conversations still running (parent's "task" tool is waiting); finished identity lives in m_taskConfigs.
    QSet<QString> m_taskConversations;
    QHash<QString, TaskConversationConfig> m_taskConfigs;
    bool m_taskConvCreationPending{false};

    // "Human Editor" sessions, keyed by the editor's document.
    struct HumanEditorSession
    {
        QString convId;
        qint64 msgId{0}; // >0: in-place edit of a stored message; 0: pending reply
        const Core::IDocument *document{nullptr};
        Core::IEditor *editor{nullptr};
        QString filePath; // throw-away temp file, removed when the editor closes
        bool committed{false}; // content already saved to the chat
    };
    QHash<const Core::IDocument *, HumanEditorSession> m_humanEditorSessions;
};
} // namespace LlamaCpp
