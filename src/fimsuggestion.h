// Copyright (C) Qt Creator contributors
// SPDX-License-Identifier: LicenseRef-Qt-Commercial OR GPL-3.0-only WITH Qt-GPL-exception-1.0

#pragma once

#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QString>

namespace LlamaCpp::Fim {

// True when the document text from the suggestion's start line (column 0) up to
// the cursor is still a case-insensitive prefix of the rendered suggestion text
// (mirrors TextSuggestion::filterSuggestions(); issue #15).
// The framework additionally requires the cursor to stay in the suggestion's block, but
// that case never reaches here (the suggestion is already cleared, so it is not visible).
inline bool renderedTextMatchesCursor(const QString &renderedText,
                                      QTextDocument *document,
                                      int startLine,
                                      int cursorPos)
{
    if (renderedText.isEmpty() || !document)
        return false;

    // fim_render() starts the replacement range at column 0 of the line the
    // suggestion was rendered at; an out-of-range line has no valid block.
    const QTextBlock block = document->findBlockByNumber(startLine - 1);
    if (!block.isValid())
        return false;
    const int start = block.position();
    if (cursorPos < start)
        return false;

    QTextCursor c(document);
    c.setPosition(start);
    c.setPosition(cursorPos, QTextCursor::KeepAnchor);
    // selectedText() joins blocks with U+2029; the rendered text uses '\n'.
    QString typed = c.selectedText();
    typed.replace(QChar(0x2029), QChar('\n'));
    return renderedText.startsWith(typed, Qt::CaseInsensitive);
}

} // namespace LlamaCpp::Fim
