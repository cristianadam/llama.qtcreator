#pragma once

#include <QColor>
#include <QString>
#include <QTextCharFormat>
#include <QVector>

#include "llamasyntaxhighlighter.h"

namespace LlamaCpp {

// The terminal theme's palette: the sixteen ANSI colors and the default
// foreground, as configured in Tools > Options > Environments > Terminal
// (the Terminal plugin's settings).
struct TerminalPalette
{
    QColor colors[16];
    QColor foreground;
};

TerminalPalette terminalPalette();

// True when \a text contains ANSI escape sequences.
bool containsAnsiSequences(const QString &text);

/*! Decodes the ANSI SGR color/style escapes in \a text into styled runs.
    Incomplete (streaming) sequences are dropped; non-SGR sequences are removed. */
QVector<HighlightFragment> decodeAnsiText(const QString &text, const QTextCharFormat &base,
                                          const TerminalPalette &palette);

// Convenience overload using the terminal theme's palette.
QVector<HighlightFragment> decodeAnsiText(const QString &text, const QTextCharFormat &base);

// Strips all ANSI escape sequences from \a text (HTML export, copy & paste).
QString stripAnsiSequences(const QString &text);

// Converts the ANSI escapes in \a text to inline HTML spans (escaped text,
// <br/> line breaks); text without escapes is returned escaped for plain labels.
QString ansiToHtml(const QString &text);

} // namespace LlamaCpp
