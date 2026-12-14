#pragma once

#include <QString>

namespace LlamaCpp {

// Renders an assistant message's thinking (Message::reasoning) as a collapsible
// block, and splits the legacy inline format for the storage migration.
class ThinkingSectionParser
{
public:
    static QString formatThinkingHtml(const QString &content, bool isFinished);

    struct LegacyThinkingSplit
    {
        QString reasoning;
        QString visible;
    };
    //! Splits \a content into the legacy inline thinking sections and the
    //! visible reply; an unterminated block consumes the rest.
    static LegacyThinkingSplit splitLegacyThinkingSections(const QString &content);
    //! The legacy inline thinking start tag (the migration's LIKE query uses
    //! it; the parse itself is case-sensitive).
    static QString legacyThinkingStartToken();
};
} // namespace LlamaCpp
