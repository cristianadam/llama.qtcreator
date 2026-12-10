#include "edit_file_tool.h"
#include "factory.h"
#include "llamatr.h"
#include "patch.h"
#include "tool_utils.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <utils/filepath.h>

#include <algorithm>

using namespace Utils;

namespace LlamaCpp::Tools {

namespace {

const bool registered = [] {
    ToolFactory::instance().registerCreator(EditFileTool{}.name(),
                                            []() { return std::make_unique<EditFileTool>(); });
    return true;
}();

//! "oldText" for a single edit, "edits[2].oldText" for several.
QString editRef(const char *field, int index, int total)
{
    if (total == 1)
        return QString::fromLatin1(field);
    return QStringLiteral("edits[%1].%2").arg(index).arg(QLatin1String(field));
}

struct Region
{
    int editIndex = 0;
    int start = 0;
    int length = 0;
    QString replacement;
};

} // namespace

QString applyTextEdits(const QString &content,
                       const QVector<QPair<QString, QString>> &edits,
                       bool replaceAll,
                       QString &newContentOut,
                       int *replacementsOut)
{
    if (edits.isEmpty())
        return QStringLiteral("no edits given");

    QString bom;
    QString text = content;
    if (text.startsWith(QChar(0xFEFF))) {
        bom = text.left(1);
        text.remove(0, 1);
    }

    // Work in LF space, restore the dominant line ending at the end.
    const bool crlf = text.contains(QStringLiteral("\r\n"));
    text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));

    QVector<Region> regions;
    const int total = edits.size();

    for (int i = 0; i < total; ++i) {
        QString old = edits.at(i).first;
        QString replacement = edits.at(i).second;
        // The file is matched in LF space; normalize the edit texts too, so
        // copied CRLF text matches and replacements cannot yield "\r\r\n".
        old.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
        replacement.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
        if (old.trimmed().isEmpty())
            return QStringLiteral("%1 must not be empty").arg(editRef("oldText", i, total));
        if (old == replacement)
            return QStringLiteral("%1: oldText and newText are identical")
                        .arg(editRef("oldText", i, total));

        // Pass 1: exact match in the original (LF-normalized) content.
        if (text.indexOf(old) != -1) {
            int pos = 0;
            int count = 0;
            QVector<int> positions;
            while ((pos = text.indexOf(old, pos)) != -1) {
                positions.append(pos);
                pos += old.size();
                ++count;
            }
            if (count > 1 && !replaceAll)
                return QStringLiteral(
                           "Found %1 occurrences of %2 in the file. The text must be unique - "
                           "provide more surrounding context, or set replace_all to true.")
                            .arg(count)
                            .arg(editRef("oldText", i, total));
            for (const int start : std::as_const(positions))
                regions.append({i, start, static_cast<int>(old.size()), replacement});
            continue;
        }

        // Pass 2: fuzzy, line-based match (tolerates trailing whitespace and
        // unicode punctuation); the old text must be complete file lines.
        QStringList pattern = old.split(QLatin1Char('\n'), Qt::KeepEmptyParts);
        const QStringList lines = text.split(QLatin1Char('\n'), Qt::KeepEmptyParts);

        auto findPositions = [&lines](const QStringList &pat) {
            QVector<int> positions;
            int cursor = 0;
            while (true) {
                const int found = Patch::locateLines(lines, pat, cursor, false);
                if (found == -1)
                    break;
                positions.append(found);
                cursor = found + pat.size();
            }
            return positions;
        };

        QVector<int> positions = findPositions(pattern);
        if (positions.isEmpty() && !pattern.isEmpty() && pattern.last().isEmpty()) {
            // Retry without a trailing empty line (tolerates a missing final newline).
            pattern.removeLast();
            positions = findPositions(pattern);
        }

        if (positions.isEmpty()) {
            QString error = QStringLiteral(
                "Could not find %1 in the file. This usually happens because of "
                "mismatched whitespace, indentation, or because the provided text "
                "doesn't cover full lines. Please read the file again to verify "
                "the exact content.")
                .arg(editRef("oldText", i, total));

            const Patch::ClosestMatch cm = Patch::closestMatch(lines, pattern, 0);
            if (cm.pos != -1 && cm.matched > 0) {
                error += QStringLiteral(
                    "\n\nClosest match at line %1: %2 of %3 lines matched.")
                    .arg(cm.pos + 1)
                    .arg(cm.matched)
                    .arg(cm.total);
                if (!cm.expected.isEmpty())
                    error += QStringLiteral(
                               "\nExpected:\n%1\nActual:\n%2")
                             .arg(cm.expected, cm.actual);
            }
            return error;
        }
        if (positions.size() > 1 && !replaceAll)
            return QStringLiteral(
                       "Found %1 occurrences of %2 in the file. The text must be unique - "
                       "provide more surrounding context, or set replace_all to true.")
                        .arg(positions.size())
                        .arg(editRef("oldText", i, total));

        const int patternSize = pattern.size();
        for (const int linePos : std::as_const(positions)) {
            int start = 0;
            for (int l = 0; l < linePos; ++l)
                start += lines.at(l).size() + 1;
            int length = 0;
            for (int l = linePos; l < linePos + patternSize; ++l)
                length += lines.at(l).size() + 1;
            length -= 1; // no newline after the last matched line
            regions.append({i, start, length, replacement});
        }
    }

    // Overlap check - all regions were matched against the original content.
    std::sort(regions.begin(), regions.end(),
              [](const Region &a, const Region &b) { return a.start < b.start; });
    for (int i = 1; i < regions.size(); ++i) {
        const Region &previous = regions.at(i - 1);
        const Region &current = regions.at(i);
        if (previous.editIndex != current.editIndex
            && previous.start + previous.length > current.start)
            return QStringLiteral("edits[%1] and edits[%2] overlap in the file. "
                                  "Merge them into one edit or target disjoint regions.")
                        .arg(previous.editIndex)
                        .arg(current.editIndex);
    }

    QString result = text;
    for (int i = regions.size() - 1; i >= 0; --i) {
        const Region &r = regions.at(i);
        result.replace(r.start, r.length, r.replacement);
    }

    if (result == text)
        return QStringLiteral(
            "No changes made: the replacements produced identical content. "
            "This can happen when the text differs only in special characters.");

    if (crlf)
        result.replace(QStringLiteral("\n"), QStringLiteral("\r\n"));

    newContentOut = bom + result;
    if (replacementsOut)
        *replacementsOut = regions.size();
    return {};
}

/* -------------------------------------------------------------- EditFileTool */

QString EditFileTool::name() const
{
    return QStringLiteral("edit_file");
}

QString EditFileTool::toolDefinition() const
{
    const QString description = R"desc(
Edits a file by replacing exact text; for small, targeted changes to a single file (apply_patch handles multi-file changes, renames, deletions).

- oldText must match the file exactly (whitespace and indentation) and occur once, unless replace_all is true; if it occurs several times, add surrounding context to make it unique.
- All edits in one call are matched against the original file (not incrementally) and must not overlap; merge changes to the same block or nearby lines into one edit.
- Read the file first and copy the current text into oldText verbatim, as small as possible while still unique.
- On failure the error explains why (closest match, expected vs actual); never assume success - re-read the file, correct oldText, retry.
)desc";

    QJsonObject oldTextProperty;
    oldTextProperty[QStringLiteral("type")] = QStringLiteral("string");
    oldTextProperty[QStringLiteral("description")] =
        QStringLiteral("Exact text to replace.");

    QJsonObject newTextProperty;
    newTextProperty[QStringLiteral("type")] = QStringLiteral("string");
    newTextProperty[QStringLiteral("description")] =
        QStringLiteral("Replacement text (must differ from oldText).");

    QJsonObject editProperties;
    editProperties[QStringLiteral("oldText")] = oldTextProperty;
    editProperties[QStringLiteral("newText")] = newTextProperty;

    QJsonObject editItem;
    editItem[QStringLiteral("type")] = QStringLiteral("object");
    editItem[QStringLiteral("properties")] = editProperties;
    editItem[QStringLiteral("required")] = QJsonArray{QStringLiteral("oldText"),
                                                       QStringLiteral("newText")};

    QJsonObject editsProperty;
    editsProperty[QStringLiteral("type")] = QStringLiteral("array");
    editsProperty[QStringLiteral("items")] = editItem;
    editsProperty[QStringLiteral("minItems")] = 1;
    editsProperty[QStringLiteral("description")] = QStringLiteral(
        "Targeted replacements, each matched against the original file.");

    QJsonObject pathProperty;
    pathProperty[QStringLiteral("type")] = QStringLiteral("string");
    pathProperty[QStringLiteral("description")] =
        QStringLiteral("File to edit; relative to the working directory, or absolute.");

    QJsonObject replaceAllProperty;
    replaceAllProperty[QStringLiteral("type")] = QStringLiteral("boolean");
    replaceAllProperty[QStringLiteral("description")] =
        QStringLiteral("Replace every occurrence of each oldText "
                       "(default: require a unique match).");

    QJsonObject properties;
    properties[QStringLiteral("path")] = pathProperty;
    properties[QStringLiteral("edits")] = editsProperty;
    properties[QStringLiteral("replace_all")] = replaceAllProperty;

    QJsonObject parameters;
    parameters[QStringLiteral("type")] = QStringLiteral("object");
    parameters[QStringLiteral("properties")] = properties;
    parameters[QStringLiteral("required")] = QJsonArray{QStringLiteral("path"),
                                                         QStringLiteral("edits")};

    QJsonObject function;
    function[QStringLiteral("name")] = QStringLiteral("edit_file");
    function[QStringLiteral("description")] = description.trimmed();
    function[QStringLiteral("parameters")] = parameters;

    QJsonObject root;
    root[QStringLiteral("type")] = QStringLiteral("function");
    root[QStringLiteral("function")] = function;

    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented));
}

QString EditFileTool::oneLineSummary(const QJsonObject &args) const
{
    const QString path = args.value("path").toString();
    if (path.isEmpty())
        return Tr::tr("Edit file");
    const int count = args.value("edits").toArray().size();
    if (count > 1)
        return Tr::tr("edit %1 (%2 blocks)").arg(codeSpan(path)).arg(count);
    return Tr::tr("edit %1").arg(codeSpan(path));
}

QString EditFileTool::streamingSummary(const QString &partialArgs) const
{
    // "path" is the first field, so a usable summary appears almost
    // immediately while the arguments are still streaming in.
    int idx = partialArgs.indexOf(QStringLiteral("\"path\""));
    if (idx == -1)
        return {};
    idx = partialArgs.indexOf(QLatin1Char(':'), idx);
    if (idx == -1)
        return {};
    const int start = partialArgs.indexOf(QLatin1Char('"'), idx + 1);
    if (start == -1)
        return {};
    int end = start + 1;
    while (end < partialArgs.size()) {
        const QChar c = partialArgs.at(end);
        if (c == QLatin1Char('"') || c == QLatin1Char('\\'))
            break;
        ++end;
    }
    const QString path = partialArgs.mid(start + 1, end - start - 1);
    if (path.isEmpty())
        return {};
    return Tr::tr("edit %1").arg(codeSpan(path));
}

QString EditFileTool::detailsMarkdown(const QJsonObject &args, const QString &result, bool ok) const
{
    // The success result already carries the unified diff as a fenced block;
    // failures show the raw error. Either way the result is shown as-is.
    Q_UNUSED(args);
    Q_UNUSED(ok);
    return result;
}

QString EditFileTool::summaryPreview(const QJsonObject &args, const QString &result, bool ok) const
{
    // Show the diff truncated on success; on failure the X icon suffices in
    // the collapsed view. +1 because the setting counts content lines, not fences.
    return ok ? truncatedPreview(detailsMarkdown(args, result, ok), toolPreviewLineCount() + 1)
              : QString();
}

QVector<SourceLocation> EditFileTool::sourceLocations(const QJsonObject &args,
                                                      const QString &result,
                                                      bool ok) const
{
    if (!ok)
        return {};
    const QString path = args.value("path").toString().trimmed();
    if (path.isEmpty())
        return {};
    // The success result carries the (100-line-capped) unified diff; one entry
    // per hunk, so locations match the diff the user saw.
    const FilePath file = absoluteWorkingPath(FilePath::fromUserInput(path));
    QVector<SourceLocation> out;
    QVector<int> lines = Patch::firstChangedLines(result);
    if (lines.isEmpty())
        lines = {1}; // no parseable hunk header: the file itself is the fallback
    for (const int line : std::as_const(lines))
        out.append({file, line});
    return out;
}

void EditFileTool::run(const QJsonObject &args,
                       std::function<void(const QString &, bool)> done) const
{
    const QString path = args.value("path").toString().trimmed();
    if (path.isEmpty())
        return done(Tr::tr("Tool error: \"path\" must be a non-empty string."), false);

    // Tolerate small-model quirks: "edits" may arrive as a JSON string, a
    // single object, or (legacy) top-level oldText/newText; normalise to an array.
    QJsonArray editsArray = args.value("edits").toArray();
    if (editsArray.isEmpty()) {
        const QJsonValue editsValue = args.value("edits");
        if (editsValue.isString()) {
            const QJsonDocument parsed =
                    QJsonDocument::fromJson(editsValue.toString().toUtf8());
            if (parsed.isArray())
                editsArray = parsed.array();
            else if (parsed.isObject())
                editsArray = QJsonArray{parsed.object()};
        } else if (editsValue.isObject()) {
            editsArray = QJsonArray{editsValue.toObject()};
        } else if (args.contains("oldText") && args.contains("newText")) {
            QJsonObject legacy;
            legacy[QStringLiteral("oldText")] = args.value("oldText");
            legacy[QStringLiteral("newText")] = args.value("newText");
            editsArray = QJsonArray{legacy};
        }
    }

    QVector<QPair<QString, QString>> edits;
    for (const QJsonValue &value : editsArray) {
        const QJsonObject edit = value.toObject();
        if (!edit.contains("oldText") || !edit.contains("newText")) {
            return done(Tr::tr("Tool error: every edit needs an \"oldText\" and a \"newText\"."),
                        false);
        }
        edits.append({edit.value("oldText").toString(), edit.value("newText").toString()});
    }
    if (edits.isEmpty())
        return done(Tr::tr("Tool error: \"edits\" must contain at least one replacement."),
                    false);

    const bool replaceAll = args.value("replace_all").toBool();

    const FilePath input = FilePath::fromUserInput(path);
    const FilePath target = absoluteWorkingPath(input);
    if (const QString error = sandboxAccessError(target, /*isWrite=*/true); !error.isEmpty())
        return done(error, false);
    if (!target.isFile()) {
        const QString reason = target.exists()
                ? Tr::tr("not a plain file")
                : notFoundError(Tr::tr("file"), input, target);
        return done(Tr::tr("Cannot edit %1: %2 Use read_file to verify the path, or write to "
                           "create the file.")
                            .arg(path, reason),
                    false);
    }

    const Result<QByteArray> readRes = target.fileContents();
    if (!readRes)
        return done(Tr::tr("Cannot edit \"%1\": %2").arg(path, readRes.error()), false);

    const QString oldContent = QString::fromUtf8(readRes.value());
    QString newContent;
    int replacements = 0;
    const QString error = applyTextEdits(oldContent, edits, replaceAll, newContent, &replacements);
    if (!error.isEmpty())
        return done(Tr::tr("Cannot edit \"%1\": %2").arg(path, error), false);

    const Result<qint64> writeRes = target.writeFileContents(newContent.toUtf8());
    if (!writeRes)
        return done(Tr::tr("Cannot edit \"%1\": %2").arg(path, writeRes.error()), false);

    QString result =
            Tr::tr("Successfully replaced %1 block(s) in %2.").arg(replacements).arg(path);
    // Show the change to the model directly (a real unified diff with context
    // and @@ headers), so it doesn't re-read the file to verify the edit.
    // Cap the diff: a huge rewrite does not need its full diff in context.
    constexpr int kMaxDiffLines = 100;
    const QString diff = Patch::unifiedDiff(Patch::normalizeForDiff(oldContent),
                                            Patch::normalizeForDiff(newContent),
                                            3,
                                            kMaxDiffLines);
    if (!diff.isEmpty())
        result += QLatin1Char('\n') + codeFence(diff, QStringLiteral("diff"));
    return done(result, true);
}

} // namespace LlamaCpp::Tools
