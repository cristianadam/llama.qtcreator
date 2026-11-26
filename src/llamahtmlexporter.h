#pragma once

#include <QString>
#include <QVector>

#include "llamatypes.h"

namespace LlamaCpp {

// Exports a conversation as self-contained HTML (styles in an inline <style>
// block) that mirrors the chat view.
class HtmlExporter
{
public:
    // A complete HTML document (doctype, <style>, one bubble per message).
    static QString conversationHtml(const QString &title, const QVector<Message> &messages);

    // The bubble markup for a single message.  Returns an empty string for
    // messages that render through their tool bubble instead (mirroring
    // ChatManager::messageToMarkdown()).
    static QString messageToHtml(const Message &msg);

    // A full HTML document for a single message (no title heading); empty when
    // \a msg has no bubble of its own (see messageToHtml()).
    static QString messageHtml(const Message &msg);
};

} // namespace LlamaCpp
