#include "memsearch_tool.h"
#include "factory.h"
#include "llamatr.h"
#include "llamastorage.h"
#include "tool_utils.h"

#include <utils/filepath.h>

#include <QDateTime>

namespace LlamaCpp::Tools {

namespace {
constexpr int kDefaultLimit = 5;
} // namespace

const bool registered = [] {
    ToolFactory::instance().registerCreator(MemSearchTool{}.name(),
                                            []() { return std::make_unique<MemSearchTool>(); });
    return true;
}();

QString MemSearchTool::name() const
{
    return QStringLiteral("memory_search");
}

QString MemSearchTool::toolDefinition() const
{
    return R"raw(
    {
        "type": "function",
        "function": {
            "name": "memory_search",
            "description": "Searches the history of previous chat conversations that happened in the current working directory by keyword and returns the best-matching message excerpts with conversation name and date. Use it when the user refers to earlier discussions, past decisions or earlier results (\"what did I say about…\", \"which port did I pick last time?\"). The matching is keyword-based, so use the words the topic was discussed with; re-query with different words if nothing comes up. An excerpt may not cover a whole message: to continue reading one, search again with words from the end of its excerpt.",
            "parameters": {
                "type": "object",
                "properties": {
                    "query": {
                        "type": "string",
                        "description": "Keywords to look for in the conversation history"
                    },
                    "limit": {
                        "type": "integer",
                        "description": "Maximum number of excerpts to return (1-15, default 5)"
                    }
                },
                "required": [ "query" ],
                "strict": true
            }
        }
    })raw";
}

QString MemSearchTool::oneLineSummary(const QJsonObject &args) const
{
    return Tr::tr("search memory: %1").arg(args.value("query").toString());
}

QString MemSearchTool::formatResults(const QString &query, const QVector<MemoryHit> &hits)
{
    if (hits.isEmpty())
        return Tr::tr("No matches in previous conversations for: %1").arg(query);

    QString out = Tr::tr("%1 match(es) in previous conversations for: %2\n")
                      .arg(hits.size())
                      .arg(query);
    int n = 1;
    for (const MemoryHit &hit : hits) {
        const QString date = QDateTime::fromMSecsSinceEpoch(hit.timestamp, Qt::LocalTime)
                                 .toString(QStringLiteral("yyyy-MM-dd"));
        out += QStringLiteral("\n%1. \"%2\" (%3, %4, %5)\n%6")
                   .arg(n++)
                   .arg(hit.convName)
                   .arg(hit.convId)
                   .arg(date)
                   .arg(hit.role)
                   .arg(hit.content);
    }
    out += Tr::tr(
        "\nAn excerpt may not cover a whole message: to continue reading one, search "
        "again with words from the end of its excerpt.");
    return out;
}

void MemSearchTool::run(const QJsonObject &args,
                        std::function<void(const QString &, bool)> done) const
{
    const QString query = args.value("query").toString().trimmed();
    if (query.isEmpty()) {
        done(Tr::tr("The query argument is empty."), false);
        return;
    }
    // The running conversation is excluded (its messages are in the model's
    // context already); search() clamps the limit.
    const int limit = args.value("limit").toInt(kDefaultLimit);

    Storage &storage = Storage::instance();
    if (!storage.memoryIndexAvailable()) {
        done(Tr::tr("Memory search is unavailable: this Qt build's SQLite has no FTS5 support."),
             false);
        return;
    }
    const QVector<MemoryHit> hits = storage.memoryIndex().search(query, limit,
                                                                 toolsWorkingDirectory().toFSPathString(),
                                                                 conversationId());
    done(formatResults(query, hits), true);
}

} // namespace LlamaCpp::Tools
