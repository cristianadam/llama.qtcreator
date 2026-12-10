#include "patch.h"

#include <QRegularExpression>

#include <algorithm>
#include <functional>

namespace LlamaCpp {
namespace Patch {

namespace {

// Unified diff hunk header: "@@ -oldStart[,oldCount] +newStart[,newCount] @@ [context]".
// Group 1 is the new-file start, group 2 the trailing context text. Shared by
// the patch parser and firstChangedLines() so their accepted spellings match.
const QRegularExpression unifiedHeaderRe(
    QStringLiteral(R"(^@@\s*-\d+,?\d*\s*\+(\d+),?\d*\s*@@\s*(.*)$)"));

} // namespace

QString stripHeredoc(const QString &input)
{
    // Tolerate patches wrapped in a heredoc: cat <<'EOF'\n...\nEOF or <<EOF\n...\nEOF
    static const QRegularExpression re(
        QStringLiteral(R"(^(?:cat\s+)?<<['"]?(\w+)['"]?\s*\n([\s\S]*?)\n\1\s*$)"));
    const auto match = re.match(input);
    if (match.hasMatch())
        return match.captured(2);
    return input;
}

QString rightTrim(const QString &s)
{
    int end = s.size();
    while (end > 0 && s.at(end - 1).isSpace())
        --end;
    return s.left(end);
}

QString normalizeUnicode(QString s)
{
    static const QRegularExpression singleQuote(QStringLiteral("[\u2018\u2019\u201A\u201B]"));
    static const QRegularExpression doubleQuote(QStringLiteral("[\u201C\u201D\u201E\u201F]"));
    static const QRegularExpression dash(QStringLiteral("[\u2010\u2011\u2012\u2013\u2014\u2015]"));
    static const QRegularExpression ellipsis(QStringLiteral("\u2026"));
    static const QRegularExpression noBreakSpace(QStringLiteral("\u00A0"));

    s.replace(singleQuote, QStringLiteral("'"));
    s.replace(doubleQuote, QStringLiteral("\""));
    s.replace(dash, QStringLiteral("-"));
    s.replace(ellipsis, QStringLiteral("..."));
    s.replace(noBreakSpace, QStringLiteral(" "));
    return s;
}

//! True for patch section markers ("*** Add File:" etc.) and the end marker.
// Only a full "*** " prefix counts, so file content like "***bold***" is not a marker.
bool isSectionMarker(const QString &line)
{
    return line == QStringLiteral("***") || line.startsWith(QStringLiteral("*** "));
}

bool lineEquals(int pass, const QString &a, const QString &b)
{
    switch (pass) {
    case 0: // exact
        return a == b;
    case 1: // trailing whitespace insensitive
        return rightTrim(a) == rightTrim(b);
    case 2: // whitespace insensitive
        return a.trimmed() == b.trimmed();
    default: // unicode punctuation normalized
        return normalizeUnicode(a.trimmed()) == normalizeUnicode(b.trimmed());
    }
}

// Counts how many leading pattern lines match at each offset (whitespace
// insensitive) and keeps the best offset, so a failed match can point the
// model at the right place in the file.
ClosestMatch closestMatch(const QStringList &lines, const QStringList &pattern, int startIndex)
{
    ClosestMatch best;
    best.total = pattern.size();
    if (pattern.isEmpty() || lines.isEmpty())
        return best;

    for (int pos = qMax(0, startIndex); pos + pattern.size() <= lines.size(); ++pos) {
        int matched = 0;
        while (matched < pattern.size()
               && lineEquals(2, lines.at(pos + matched), pattern.at(matched)))
            ++matched;
        if (matched > best.matched) {
            best = ClosestMatch{};
            best.pos = pos;
            best.matched = matched;
            best.total = pattern.size();
            if (matched < pattern.size()) {
                best.expected = pattern.at(matched);
                best.actual = lines.at(pos + matched);
            }
        }
    }
    return best;
}

namespace {

int tryMatch(const QStringList &lines,
             const QStringList &pattern,
             int startIndex,
             int pass,
             bool eof)
{
    const int n = lines.size();
    const int p = pattern.size();
    if (p == 0 || n < p)
        return -1;

    auto matchesAt = [pass, &lines, &pattern](int pos) {
        for (int j = 0; j < pattern.size(); ++j) {
            if (!lineEquals(pass, lines.at(pos + j), pattern.at(j)))
                return false;
        }
        return true;
    };

    // With an EOF anchor, try matching at the very end of the file first
    if (eof) {
        const int fromEnd = n - p;
        if (fromEnd >= 0 && matchesAt(fromEnd))
            return fromEnd;
    }

    // Forward search from the cursor
    for (int pos = qMax(0, startIndex); pos + p <= n; ++pos) {
        if (matchesAt(pos))
            return pos;
    }

    return -1;
}

} // namespace

int locateLines(const QStringList &lines,
                const QStringList &pattern,
                int startIndex,
                bool eof)
{
    if (pattern.isEmpty())
        return -1;

    for (int pass = 0; pass < 4; ++pass) {
        const int found = tryMatch(lines, pattern, startIndex, pass, eof);
        if (found != -1)
            return found;
    }
    return -1;
}

QString parse(const QString &patchText, QVector<Hunk> &hunksOut)
{
    const QString text = stripHeredoc(patchText.trimmed());
    QStringList lines = text.split(QLatin1Char('\n'), Qt::KeepEmptyParts);
    // Tolerate CRLF input: strip a trailing carriage return from every line
    // so it does not leak into file contents or break context matching.
    for (auto &line : lines)
        if (line.endsWith(QLatin1Char('\r')))
            line.chop(1);

    bool hasBegin = false;
    bool hasEnd = false;
    bool hasSection = false;
    for (const QString &line : std::as_const(lines)) {
        const QString trimmed = line.trimmed();
        if (trimmed == QStringLiteral("*** Begin Patch"))
            hasBegin = true;
        else if (trimmed == QStringLiteral("*** End Patch"))
            hasEnd = true;
        else if (trimmed.startsWith(QStringLiteral("*** Add File:"))
                 || trimmed.startsWith(QStringLiteral("*** Update File:"))
                 || trimmed.startsWith(QStringLiteral("*** Delete File:")))
            hasSection = true;
    }

    // Tolerate models that forgot the envelope markers
    if (hasSection && (!hasBegin || !hasEnd)) {
        QStringList wrapped;
        if (!hasBegin)
            wrapped << QStringLiteral("*** Begin Patch");
        for (const QString &line : std::as_const(lines))
            wrapped << line;
        if (!hasEnd)
            wrapped << QStringLiteral("*** End Patch");
        lines = wrapped;
    }

    int beginIdx = -1;
    int endIdx = -1;
    for (int i = 0; i < lines.size(); ++i) {
        const QString trimmed = lines.at(i).trimmed();
        if (trimmed == QStringLiteral("*** Begin Patch"))
            beginIdx = i;
        else if (trimmed == QStringLiteral("*** End Patch"))
            endIdx = i;
    }

    if (beginIdx == -1 || endIdx == -1 || beginIdx >= endIdx)
        return QStringLiteral("Invalid patch format: missing Begin/End markers");

    int i = beginIdx + 1;
    while (i < endIdx) {
        const QString line = lines.at(i);

        if (line.startsWith(QStringLiteral("*** Add File:"))) {
            const QString path = line.mid(QStringLiteral("*** Add File:").size()).trimmed();
            if (path.isEmpty())
                return QStringLiteral("Invalid add file path");

            Hunk hunk;
            hunk.type = HunkType::Add;
            hunk.path = path;

            ++i;
            while (i < endIdx && !isSectionMarker(lines.at(i))) {
                const QString contentLine = lines.at(i);
                // Every line is file content; a '+' prefix is stripped,
                // but a missing prefix is tolerated, not rejected.
                const QString content = contentLine.startsWith(QLatin1Char('+'))
                        ? contentLine.mid(1)
                        : contentLine;
                hunk.contents += content + QLatin1Char('\n');
                ++i;
            }
            if (hunk.contents.endsWith(QLatin1Char('\n')))
                hunk.contents.chop(1);

            hunksOut.append(hunk);
        } else if (line.startsWith(QStringLiteral("*** Delete File:"))) {
            const QString path = line.mid(QStringLiteral("*** Delete File:").size()).trimmed();
            if (path.isEmpty())
                return QStringLiteral("Invalid delete file path");

            Hunk hunk;
            hunk.type = HunkType::Delete;
            hunk.path = path;
            hunksOut.append(hunk);

            ++i;
        } else if (line.startsWith(QStringLiteral("*** Update File:"))) {
            const QString path = line.mid(QStringLiteral("*** Update File:").size()).trimmed();
            if (path.isEmpty())
                return QStringLiteral("Invalid update file path");

            Hunk hunk;
            hunk.type = HunkType::Update;
            hunk.path = path;

            ++i;
            if (i < endIdx && lines.at(i).startsWith(QStringLiteral("*** Move to:"))) {
                hunk.movePath = lines.at(i).mid(QStringLiteral("*** Move to:").size()).trimmed();
                if (hunk.movePath.isEmpty())
                    return QStringLiteral("Invalid move file path");
                ++i;
            }

            while (i < endIdx && !lines.at(i).startsWith(QLatin1Char('*'))) {
                if (!lines.at(i).startsWith(QLatin1Char('@'))) {
                    ++i;
                    continue;
                }

                UpdateChunk chunk;
                const QString header = lines.at(i);
                const auto match = unifiedHeaderRe.match(header);
                if (match.hasMatch()) {
                    chunk.changeContext = match.captured(2).trimmed();
                } else {
                    chunk.changeContext = header.mid(2).trimmed();
                }
                ++i;

                while (i < endIdx && !lines.at(i).startsWith(QLatin1Char('@'))) {
                    const QString changeLine = lines.at(i);
                    if (changeLine == QStringLiteral("*** End of File")) {
                        chunk.endOfFile = true;
                        ++i;
                        break;
                    }
                    if (changeLine.startsWith(QLatin1Char('*')))
                        break;
                    if (changeLine.startsWith(QLatin1Char(' '))) {
                        chunk.oldLines << changeLine.mid(1);
                        chunk.newLines << changeLine.mid(1);
                        chunk.rawLines << changeLine;
                    } else if (changeLine.startsWith(QLatin1Char('-'))) {
                        chunk.oldLines << changeLine.mid(1);
                        chunk.rawLines << changeLine;
                    } else if (changeLine.startsWith(QLatin1Char('+'))) {
                        chunk.newLines << changeLine.mid(1);
                        chunk.rawLines << changeLine;
                    } else if (changeLine.trimmed().isEmpty()) {
                        // Tolerate a model that omits the ' ' on empty context lines.
                        chunk.oldLines << QString();
                        chunk.newLines << QString();
                        chunk.rawLines << QStringLiteral(" ");
                    } else {
                        // A missing ' ', '-' or '+' prefix is genuinely
                        // ambiguous here (context? addition? removal?), so
                        // fail with an explicit format reminder.
                        return QStringLiteral(
                                     "Invalid update chunk line in %1 (line %2): %3\n"
                                     "Every line inside a @@ hunk must start with a space "
                                     "(context), '-' (remove) or '+' (add).")
                                    .arg(hunk.path)
                                    .arg(i + 1)
                                    .arg(rightTrim(changeLine).left(80));
                    }
                    ++i;
                }

                hunk.chunks.append(chunk);
            }

            if (hunk.chunks.isEmpty())
                return QStringLiteral("Invalid update hunk for %1: expected at least one @@ chunk")
                            .arg(path);

            hunksOut.append(hunk);
        } else {
            ++i;
        }
    }

    if (hunksOut.isEmpty())
        return QStringLiteral("no hunks found");

    return {};
}

QString applyUpdateChunks(const QString &oldContents,
                          const QVector<UpdateChunk> &chunks,
                          const QString &filePath,
                          QString &newContentsOut)
{
    QString bom;
    QString body = oldContents;
    if (body.startsWith(QChar(0xFEFF))) {
        bom = body.left(1);
        body.remove(0, 1);
    }

    QStringList lines = body.split(QLatin1Char('\n'), Qt::KeepEmptyParts);
    // Drop the trailing empty element for consistent line counting
    if (!lines.isEmpty() && lines.last().isEmpty())
        lines.removeLast();

    struct Replacement
    {
        int start;
        int count;
        QStringList newLines;
    };
    QVector<Replacement> replacements;
    int lineIndex = 0;

    for (const UpdateChunk &chunk : std::as_const(chunks)) {
        if (!chunk.changeContext.isEmpty()) {
            const int contextIdx = locateLines(lines, {chunk.changeContext}, lineIndex, false);
            if (contextIdx == -1)
                return QStringLiteral("Failed to find context '%1' in %2")
                            .arg(chunk.changeContext, filePath);
            lineIndex = contextIdx + 1;
        }

        if (chunk.oldLines.isEmpty()) {
            const int insertionIdx = (!lines.isEmpty() && lines.last().isEmpty()) ? lines.size() - 1
                                                                                  : lines.size();
            replacements.append({insertionIdx, 0, chunk.newLines});
            continue;
        }

        QStringList pattern = chunk.oldLines;
        QStringList newSlice = chunk.newLines;
        int found = locateLines(lines, pattern, lineIndex, chunk.endOfFile);

        // Retry without a trailing empty line (tolerates a missing final newline)
        if (found == -1 && !pattern.isEmpty() && pattern.last().isEmpty()) {
            pattern.removeLast();
            if (!newSlice.isEmpty() && newSlice.last().isEmpty())
                newSlice.removeLast();
            found = locateLines(lines, pattern, lineIndex, chunk.endOfFile);
        }

        if (found == -1) {
            QString message = QStringLiteral("Failed to find expected lines in %1:\n%2")
                                  .arg(filePath, chunk.oldLines.join(QLatin1Char('\n')));

            int early = -1;
            if (lineIndex > 0)
                early = locateLines(lines, pattern, 0, false);

            if (early != -1 && early < lineIndex) {
                // The chunk does match - just earlier than the previous chunk,
                // i.e. the hunks are out of file order.
                message += QStringLiteral(
                               "\n\nThe chunk matches at line %1, but the previous chunk ended at "
                               "line %2. Hunks of one file must appear in file order.")
                            .arg(early + 1)
                            .arg(lineIndex);
            } else {
                const ClosestMatch cm = closestMatch(lines, pattern, lineIndex);
                if (cm.pos != -1 && cm.matched > 0) {
                    message += QStringLiteral(
                                   "\n\nClosest match at line %1: %2 of %3 lines matched.")
                                .arg(cm.pos + 1)
                                .arg(cm.matched)
                                .arg(cm.total);
                    if (!cm.expected.isEmpty())
                        message += QStringLiteral(
                                       "\nExpected:\n%1\nActual:\n%2")
                                    .arg(cm.expected, cm.actual);
                }
            }
            return message;
        }

        replacements.append({found, static_cast<int>(pattern.size()), newSlice});
        lineIndex = found + static_cast<int>(pattern.size());
    }

    std::sort(replacements.begin(),
              replacements.end(),
              [](const Replacement &a, const Replacement &b) { return a.start < b.start; });

    // Apply in reverse order so earlier indices stay valid
    for (int i = replacements.size() - 1; i >= 0; --i) {
        const Replacement &r = replacements.at(i);
        lines.erase(lines.begin() + r.start, lines.begin() + r.start + r.count);
        for (int j = r.newLines.size() - 1; j >= 0; --j)
            lines.insert(r.start, r.newLines.at(j));
    }

    QString result = lines.join(QLatin1Char('\n'));
    if (!result.isEmpty() && !result.endsWith(QLatin1Char('\n')))
        result += QLatin1Char('\n');

    newContentsOut = bom + result;
    return {};
}

QString normalizeForDiff(const QString &text)
{
    QString out = text;
    out.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    if (out.startsWith(QChar(0xFEFF)))
        out.remove(0, 1);
    return out;
}

QString unifiedDiff(const QString &oldText,
                    const QString &newText,
                    int contextLines,
                    int maxLines)
{
    if (oldText == newText)
        return {};

    auto splitLines = [](const QString &text) {
        QStringList lines = text.split(QLatin1Char('\n'), Qt::KeepEmptyParts);
        // A trailing newline does not start a new line ("a\n" is one line).
        if (!lines.isEmpty() && lines.last().isEmpty())
            lines.removeLast();
        return lines;
    };
    const QStringList oldLines = splitLines(oldText);
    const QStringList newLines = splitLines(newText);

    // Trim the common prefix and suffix; only the middle can differ.
    int prefix = 0;
    while (prefix < oldLines.size() && prefix < newLines.size()
           && oldLines.at(prefix) == newLines.at(prefix))
        ++prefix;
    int suffix = 0;
    while (suffix < oldLines.size() - prefix
           && suffix < newLines.size() - prefix
           && oldLines.at(oldLines.size() - 1 - suffix)
              == newLines.at(newLines.size() - 1 - suffix))
        ++suffix;

    const int oldMidStart = prefix;
    const int oldMidEnd = oldLines.size() - suffix; // exclusive
    const int newMidStart = prefix;
    const int newMidEnd = newLines.size() - suffix; // exclusive
    const int n = oldMidEnd - oldMidStart;
    const int m = newMidEnd - newMidStart;

    // Edit script over the middle region: LCS via DP, with a size cap - a
    // middle too large for the table is treated as one wholesale replacement.
    struct Op
    {
        int oldIdx; // -1 for insertions
        int newIdx; // -1 for deletions
        char kind;  // ' ', '-', '+'
    };
    QVector<Op> mid;
    if (qint64(n + 1) * (m + 1) > 4000000) {
        mid.reserve(n + m);
        for (int i = oldMidStart; i < oldMidEnd; ++i)
            mid.append({i, -1, '-'});
        for (int j = newMidStart; j < newMidEnd; ++j)
            mid.append({-1, j, '+'});
    } else {
        QVector<int> dp(size_t(n + 1) * (m + 1), 0);
        const auto at = [&dp, m](int i, int j) -> int & { return dp[size_t(i) * (m + 1) + j]; };
        for (int i = n - 1; i >= 0; --i) {
            for (int j = m - 1; j >= 0; --j) {
                at(i, j) = oldLines.at(oldMidStart + i) == newLines.at(newMidStart + j)
                        ? at(i + 1, j + 1) + 1
                        : qMax(at(i + 1, j), at(i, j + 1));
            }
        }
        int i = 0;
        int j = 0;
        mid.reserve(n + m);
        while (i < n && j < m) {
            if (oldLines.at(oldMidStart + i) == newLines.at(newMidStart + j)) {
                mid.append({oldMidStart + i, newMidStart + j, ' '});
                ++i;
                ++j;
            } else if (at(i + 1, j) >= at(i, j + 1)) {
                mid.append({oldMidStart + i, -1, '-'});
                ++i;
            } else {
                mid.append({-1, newMidStart + j, '+'});
                ++j;
            }
        }
        while (i < n)
            mid.append({oldMidStart + i++, -1, '-'});
        while (j < m)
            mid.append({-1, newMidStart + j++, '+'});
    }

    // Full script: kept prefix, the middle, kept suffix.
    struct ScriptLine
    {
        char kind;
        QString text;
    };
    QVector<ScriptLine> script;
    script.reserve(prefix + mid.size() + suffix);
    for (int i = 0; i < prefix; ++i)
        script.append({' ', oldLines.at(i)});
    for (const Op &op : std::as_const(mid)) {
        const QString text = op.kind == QLatin1Char('+') ? newLines.at(op.newIdx)
                                                         : oldLines.at(op.oldIdx);
        script.append({op.kind, text});
    }
    for (int s = 0; s < suffix; ++s) {
        const int oi = oldLines.size() - suffix + s;
        script.append({' ', oldLines.at(oi)});
    }

    // Cumulative line counts per side, for the @@ header numbers.
    QVector<int> oldCum(script.size() + 1, 0);
    QVector<int> newCum(script.size() + 1, 0);
    for (int k = 0; k < script.size(); ++k) {
        oldCum[k + 1] = oldCum[k] + (script.at(k).kind != QLatin1Char('+') ? 1 : 0);
        newCum[k + 1] = newCum[k] + (script.at(k).kind != QLatin1Char('-') ? 1 : 0);
    }

    // Change runs, merged when they sit within 2*contextLines of each other
    // (their context would overlap anyway).
    QVector<QPair<int, int>> runs; // script index ranges, inclusive
    int idx = 0;
    while (idx < script.size()) {
        if (script.at(idx).kind == QLatin1Char(' ')) {
            ++idx;
            continue;
        }
        const int start = idx;
        while (idx < script.size() && script.at(idx).kind != QLatin1Char(' '))
            ++idx;
        runs.append({start, idx - 1});
    }
    QVector<QPair<int, int>> hunks;
    for (const auto &run : std::as_const(runs)) {
        if (!hunks.isEmpty()
            && run.first - hunks.last().second <= 2 * contextLines + 1)
            hunks.last().second = run.second;
        else
            hunks.append(run);
    }

    QString diff;
    int emitted = 0;
    bool truncated = false;
    for (const auto &hunk : std::as_const(hunks)) {
        const int hunkStart = qMax(0, hunk.first - contextLines);
        const int hunkEnd = qMin(script.size() - 1, hunk.second + contextLines);
        const int oldCount = oldCum[hunkEnd + 1] - oldCum[hunkStart];
        const int newCount = newCum[hunkEnd + 1] - newCum[hunkStart];
        // A pure insertion/deletion hunk anchors on the line before it
        // (0 at the very start), like git's "-a,0" / "+a,0".
        const int oldStart = oldCount != 0 ? oldCum[hunkStart] + 1 : oldCum[hunkStart];
        const int newStart = newCount != 0 ? newCum[hunkStart] + 1 : newCum[hunkStart];

        const QString header = QStringLiteral("@@ -%1,%2 +%3,%4 @@")
                .arg(oldStart)
                .arg(oldCount)
                .arg(newStart)
                .arg(newCount);
        if (maxLines > 0 && emitted >= maxLines) {
            truncated = true;
            break;
        }
        diff += header + QLatin1Char('\n');
        ++emitted;
        for (int k = hunkStart; k <= hunkEnd; ++k) {
            if (maxLines > 0 && emitted >= maxLines) {
                truncated = true;
                break;
            }
            diff += QLatin1Char(script.at(k).kind) + script.at(k).text + QLatin1Char('\n');
            ++emitted;
        }
        if (truncated)
            break;
    }
    if (truncated)
        diff += QStringLiteral("... (diff truncated)\n");

    while (diff.endsWith(QLatin1Char('\n')))
        diff.chop(1);
    return diff;
}

QVector<int> firstChangedLines(const QString &diffText)
{
    // "@@ -oldStart,oldCount +newStart,newCount @@"; counts are optional (git
    // omits them for 1). Only newStart is captured. The same (lenient) header
    // regex as the patch parser accepts.
    QVector<int> out;
    const QStringList lines = diffText.split(QLatin1Char('\n'));
    bool inHunk = false;
    int newLine = 0;       // 1-based new-file line of the next body line
    int hunkStart = 0;     // the current hunk's new-file start
    int firstAdded = -1;   // new-file line of the first '+' line, or -1
    const auto flush = [&]() {
        if (inHunk)
            out.append(firstAdded != -1 ? firstAdded : qMax(1, hunkStart));
    };

    for (const QString &line : std::as_const(lines)) {
        const QRegularExpressionMatch m = unifiedHeaderRe.match(line);
        if (m.hasMatch()) {
            flush();
            inHunk = true;
            hunkStart = m.captured(1).toInt();
            newLine = hunkStart;
            firstAdded = -1;
            continue;
        }
        if (!inHunk)
            continue;
        if (line.isEmpty()) {
            // A blank context line whose space prefix was trimmed; blank lines
            // after the hunk body land here too (harmless, flush() ignores newLine).
            ++newLine;
        } else if (line.at(0) == QLatin1Char('+')) {
            if (firstAdded == -1)
                firstAdded = newLine;
            ++newLine;
        } else if (line.at(0) != QLatin1Char('-') && line.at(0) != QLatin1Char('\\')) {
            ++newLine; // a context line; removed lines and the no-newline marker do not
        }
    }
    flush();
    return out;
}

} // namespace Patch
} // namespace LlamaCpp
