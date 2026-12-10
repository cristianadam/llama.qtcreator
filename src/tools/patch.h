#pragma once

#include <QString>
#include <QStringList>
#include <QVector>

namespace LlamaCpp {
namespace Patch {

struct ClosestMatch
{
    int pos = -1;
    int matched = 0;
    int total = 0;
    QString expected;
    QString actual;
};

struct UpdateChunk
{
    QStringList oldLines; // lines as they appear in the file (context + removed)
    QStringList newLines; // lines the file should contain instead (context + added)
    QStringList rawLines; // change lines as received, with ' ' / '-' / '+' prefixes (diff display)
    QString changeContext; // optional text after "@@" used to disambiguate the match
    bool endOfFile = false; // anchor the chunk to the end of the file
};

enum class HunkType
{
    Add,
    Delete,
    Update
};

struct Hunk
{
    HunkType type = HunkType::Add;
    QString path;
    QString contents; // Add only
    QString movePath; // Update only, empty when there is no rename
    QVector<UpdateChunk> chunks; // Update only
};

/** Parses a patch in the opencode apply_patch format (see patch.cpp).
 *  Returns "" on success, otherwise a human-readable error;
 *  parsed hunks are written to \a hunksOut. */
QString parse(const QString &patchText, QVector<Hunk> &hunksOut);

/** Fuzzy-locates \a pattern in \a lines from \a startIndex, trying exact,
 *  trailing-whitespace, whitespace and unicode-insensitive passes.
 *  Returns the 0-based index, or -1 if not found. */
int locateLines(const QStringList &lines,
                const QStringList &pattern,
                int startIndex,
                bool eof = false);

/** Finds where \a pattern comes closest to matching in \a lines from
 *  \a startIndex, for diagnostic error messages.
 *  Returns the best offset and the first expected/actual mismatch pair. */
ClosestMatch closestMatch(const QStringList &lines,
                          const QStringList &pattern,
                          int startIndex);

/** Applies update chunks to \a oldContents, writing the result to
 *  \a newContentsOut. Chunks must appear in file order; each is located by a
 *  four-pass fuzzy match. Returns "" on success, otherwise an error with a fix hint. */
QString applyUpdateChunks(const QString &oldContents,
                          const QVector<UpdateChunk> &chunks,
                          const QString &filePath,
                          QString &newContentsOut);

/** Normalizes text for feeding to  unifiedDiff(): CRLF -> LF and strips a
 *  leading UTF-8 BOM, so both sides of a diff are in the same spelling. */
QString normalizeForDiff(const QString &text);

/** Generates a line-based unified diff (LCS, context hunks, "@@" headers);
 *  "" when identical; capped at \a maxLines lines (0 = no cap). When capped,
 *  the output may carry one line more than \a maxLines: the trailing
 *  "... (diff truncated)" note is not counted against the cap. */
QString unifiedDiff(const QString &oldText,
                    const QString &newText,
                    int contextLines = 3,
                    int maxLines = 0);

/** The 1-based new-file line of the first added line of each hunk in a unified
 *  diff (or text embedding one); the hunk start, clamped to 1, when there is no
 *  added line. Scans "@@ -a,b +c,d @@" headers, so surrounding text is fine. */
QVector<int> firstChangedLines(const QString &diffText);

} // namespace Patch
} // namespace LlamaCpp
