#pragma once

#include <QDateTime>
#include <QJsonObject>
#include <QMap>
#include <QString>
#include <QVariant>
#include <QVector>

namespace LlamaCpp {

struct TimingReport
{
    double cache_n{0};
    double prompt_n{0};
    double prompt_ms{0};
    double predicted_n{0};
    double predicted_ms{0};
    // Wall-clock turn duration in ms, stamped client-side; 0 for old messages.
    qint64 turn_ms{0};
};

struct PromptProgress
{
    int total{0};
    int cache{0};
    int processed{0};
    qint64 time_ms{0};
};

// Messages form a tree (hidden root, parent/children in the DB) so editing
// an old message adds a sibling branch; the current branch ends at its leaf.

struct Message
{
    qint64 id; // 64-bit is plenty
    QString convId;
    QString type;     // "text" | "root"
    qint64 timestamp; // from QDateTime::currentMSecsSinceEpoch()
    QString role;     // "user" | "assistant" | "system" | "tool"
    QString content;
    // The assistant's thinking, kept separate from the visible reply (like the web
    // UI's reasoningContent) and sent as reasoning_content; never part of content.
    QString reasoning;
    TimingReport timings;
    PromptProgress promptProgress;
    QList<QVariantMap> extra; // array of MessageExtra

    // Node relations - stored in the DB, not serialised directly
    qint64 parent;
    QList<qint64> children;
    QString toolCallInProgress; // name of the tool call currently being streamed in
    QString toolCallPreview;    // optional summary of the partial arguments, e.g. "Add src/main.cpp"

    // Transient (not persisted): a context-overflow error means the (empty)
    // assistant message must not be committed; the turn ends with an error.
    bool overflowError = false;
};

struct MessageExtraTextFile
{
    QString type = "textFile";
    QString name;
    QString content;
};

struct MessageExtraImageFile
{
    QString type = "imageFile";
    QString name;
    QString base64Url;
};

struct MessageExtraAudioFile
{
    QString type = "audioFile";
    QString name;
    QString base64Data;
    QString mimeType;
};

struct MessageExtraContext
{
    QString type = "context";
    QString name;
    QString content;
};

using APIMessageContentPart = QJsonObject; // will contain type, text, image_url, etc.

struct APIMessage
{
    QString role;
    QVariant content; // QString or QList<APIMessageContentPart>
};

struct Conversation
{
    QString id; // e.g. "conv-1234567890-1" (opaque; never parsed)
    qint64 lastModified{-1};
    qint64 currNode{-1}; // id of the node currently shown
    QString name;
    QString parentId; // id of the parent conversation (empty for top-level); set for task (sub-agent) conversations
    QString workdir; // working directory the conversation happened in (memory_search scope)
};

struct ViewingChat
{
    Conversation conv;
    QVector<Message> messages;
};

struct LlamaCppServerProps
{
    QString role; // "router" in multi-model mode, "model" in single-model mode
    QString build_info;
    QString model_path;
    QString model_ftype; // e.g. "Q8_0"
    int total_slots = 0;
    int n_ctx = 0;
    QString chat_template;
    QString chat_template_tool_use; // only present with --jinja
    QStringList reasoningEffortLevels; // chat_template_caps.reasoning_effort_levels
    QString bos_token;
    QString eos_token;

    struct Modalities
    {
        bool vision = false;
        bool audio = false;
    } modalities;
};

} // namespace LLamaCpp
