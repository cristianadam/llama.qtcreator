#include "apply_patch_tool.h"
#include "factory.h"
#include "llamatr.h"
#include "patch.h"
#include "tool_utils.h"

#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QPair>
#include <QJsonDocument>
#include <QJsonObject>

#include <utils/filepath.h>

using namespace Utils;

namespace LlamaCpp {

namespace {

const bool registered = [] {
    ToolFactory::instance().registerCreator(ApplyPatchTool{}.name(),
                                            []() { return std::make_unique<ApplyPatchTool>(); });
    return true;
}();

QString readPatchedLines(const QString &path)
{
    const FilePath target = absoluteWorkingPath(FilePath::fromUserInput(path));
    if (!target.isFile())
        return {};
    const Result<QByteArray> readRes = target.fileContents();
    if (!readRes)
        return {};
    return QString::fromUtf8(readRes.value());
}

/** Renders update hunks as a unified diff. Header line numbers come from
 *  locating each hunk's new lines in the patched file; no numbers on failure.
 *  A moved file is read at its new path (the old one is gone). */
QString unifiedDiffFor(const Patch::Hunk &hunk)
{
    QStringList newLines;
    const QString patched
        = readPatchedLines(hunk.movePath.isEmpty() ? hunk.path : hunk.movePath);
    if (!patched.isEmpty()) {
        newLines = patched.split(QLatin1Char('\n'), Qt::KeepEmptyParts);
        if (!newLines.isEmpty() && newLines.last().isEmpty())
            newLines.removeLast();
    }

    QString diff;
    int cursor = 0;     // 0-based search position in newLines
    int prevOldStart = -1; // 1-based
    int prevOldCount = 0;
    int prevFound = -1; // 0-based
    int prevNewCount = 0;

    for (const Patch::UpdateChunk &chunk : std::as_const(hunk.chunks)) {
        const int oldCount = chunk.oldLines.size();
        const int newCount = chunk.newLines.size();

        int found = -1;
        if (!newLines.isEmpty()) {
            if (newCount == 0)
                found = cursor;
            else
                found = Patch::locateLines(newLines, chunk.newLines, cursor, false);
        }

        QString header = QStringLiteral("@@");
        if (found != -1) {
            const int newStart = found + 1;
            const int gap = prevFound == -1 ? 0 : qMax(0, found - (prevFound + prevNewCount));
            const int oldStart = prevOldStart == -1 ? newStart : prevOldStart + prevOldCount + gap;
            header += QStringLiteral(" -%1,%2 +%3,%4 @@").arg(oldStart)
                                .arg(oldCount)
                                .arg(newStart)
                                .arg(newCount);
            if (!chunk.changeContext.isEmpty())
                header += QLatin1Char(' ') + chunk.changeContext;

            cursor = qMax(cursor, found + newCount);
            prevOldStart = oldStart;
            prevOldCount = oldCount;
            prevFound = found;
            prevNewCount = newCount;
        } else if (!chunk.changeContext.isEmpty()) {
            header += QLatin1Char(' ') + chunk.changeContext;
        }

        diff += header + QLatin1Char('\n');
        for (const QString &line : std::as_const(chunk.rawLines))
            diff += line + QLatin1Char('\n');
    }

    return diff.trimmed();
}

} // namespace

QString ApplyPatchTool::name() const
{
    return QStringLiteral("apply_patch");
}

QString ApplyPatchTool::toolDefinition() const
{
    const QString description = R"desc(
Apply a patch that creates, updates and/or deletes files.
The patch is wrapped in *** Begin Patch / *** End Patch markers and has one section per file.

*** Add File: <path> - create a new file or fully replace it; every following line is content prefixed with +.

*** Update File: <path> - modify with one or more hunks; optionally followed by *** Move to: <new path> to rename. Each hunk starts with @@ (optionally a context line to disambiguate, e.g. @@ def main():). In a hunk: a line starting with a space is context (unchanged), - removes a line, + adds a line.

*** Delete File: <path> - delete; nothing follows.

Example:

*** Begin Patch
*** Add File: hello.txt
+Hello world
*** Update File: src/app.py
@@ def greet():
 def greet():
-    print("Hi")
+    print("Hello, world!")
 def farewell():
     pass
*** Delete File: obsolete.txt
*** End Patch

Guidelines:
- Include at least 3 context lines around each change (if a line repeats, add context or an @@ context line).
- When changing a function or a block, rewrite the whole unit instead of scattered line edits.
- If the change touches most of a file or the file is small, prefer *** Add File: with the full new content.
- A hunk with no removed lines is an insertion; *** End of File anchors it to the file end.
- If a hunk cannot be located, the error reports the closest match - adjust and retry.
)desc";

    QJsonObject patchTextProperty;
    patchTextProperty[QStringLiteral("type")] = QStringLiteral("string");
    patchTextProperty[QStringLiteral("description")] = QStringLiteral(
        "The full patch text; file paths are relative to the workspace root (or absolute).");

    QJsonObject properties;
    properties[QStringLiteral("patchText")] = patchTextProperty;

    QJsonObject parameters;
    parameters[QStringLiteral("type")] = QStringLiteral("object");
    parameters[QStringLiteral("properties")] = properties;
    parameters[QStringLiteral("required")] = QJsonArray{QStringLiteral("patchText")};

    QJsonObject function;
    function[QStringLiteral("name")] = QStringLiteral("apply_patch");
    function[QStringLiteral("description")] = description.trimmed();
    function[QStringLiteral("parameters")] = parameters;

    QJsonObject root;
    root[QStringLiteral("type")] = QStringLiteral("function");
    root[QStringLiteral("function")] = function;

    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented));
}

QString hunkSummary(Patch::HunkType type, const QString &path, const QString &movePath)
{
    switch (type) {
    case Patch::HunkType::Add:
        return Tr::tr("Add %1").arg(codeSpan(path));
    case Patch::HunkType::Delete:
        return Tr::tr("Delete %1").arg(codeSpan(path));
    case Patch::HunkType::Update:
        if (movePath.isEmpty())
            return Tr::tr("Edit %1").arg(codeSpan(path));
        return Tr::tr("Move %1 to %2").arg(codeSpan(path), codeSpan(movePath));
    }
    return Tr::tr("Apply patch");
}

QString ApplyPatchTool::oneLineSummary(const QJsonObject &args) const
{
    QVector<Patch::Hunk> hunks;
    if (!Patch::parse(args.value("patchText").toString(), hunks).isEmpty() || hunks.isEmpty())
        return Tr::tr("Apply patch");

    if (hunks.size() == 1)
        return hunkSummary(hunks.first().type, hunks.first().path, hunks.first().movePath);

    return Tr::tr("Apply patch to %1 files").arg(hunks.size());
}

QString ApplyPatchTool::streamingSummary(const QString &partialArgs) const
{
    // Extracts the first file section from the raw (JSON-escaped) argument
    // text as it is being streamed, so the UI can show "Add src/main.cpp"
    // long before the patch is complete.
    auto findSection = [&partialArgs](const QString &marker) -> QPair<int, QString> {
        const int idx = partialArgs.indexOf(marker);
        if (idx == -1)
            return { -1, QString() };
        int start = idx + marker.size();
        int end = start;
        while (end < partialArgs.size()) {
            const QChar c = partialArgs.at(end);
            if (c == QLatin1Char('\\') || c == QLatin1Char('"'))
                break;
            ++end;
        }
        return { idx, partialArgs.mid(start, end - start).trimmed() };
    };

    const auto add = findSection(QStringLiteral("*** Add File:"));
    const auto update = findSection(QStringLiteral("*** Update File:"));
    const auto del = findSection(QStringLiteral("*** Delete File:"));

    int pos = -1;
    Patch::HunkType type = Patch::HunkType::Add;
    QString path;
    QString movePath;

    if (add.first != -1 && !add.second.isEmpty()) {
        pos = add.first;
        type = Patch::HunkType::Add;
        path = add.second;
    }
    if (update.first != -1 && !update.second.isEmpty()
        && (pos == -1 || update.first < pos)) {
        pos = update.first;
        type = Patch::HunkType::Update;
        path = update.second;
        // A rename is only in effect when it appears before the first hunk
        const int moveIdx = partialArgs.indexOf(QStringLiteral("*** Move to:"), update.first);
        const int hunkIdx = partialArgs.indexOf(QLatin1Char('@'), update.first);
        if (moveIdx != -1 && (hunkIdx == -1 || moveIdx < hunkIdx)) {
            const auto move = findSection(QStringLiteral("*** Move to:"));
            if (!move.second.isEmpty())
                movePath = move.second;
        }
    }
    if (del.first != -1 && !del.second.isEmpty() && (pos == -1 || del.first < pos)) {
        pos = del.first;
        type = Patch::HunkType::Delete;
        path = del.second;
    }

    if (pos == -1)
        return {};
    return hunkSummary(type, path, movePath);
}

QString ApplyPatchTool::detailsMarkdown(const QJsonObject &args, const QString &result, bool ok) const
{
    if (!ok)
        return result;

    QVector<Patch::Hunk> hunks;
    if (!Patch::parse(args.value("patchText").toString(), hunks).isEmpty())
        return result;

    QString md;
    // The summary already names the file for single-file patches, so headers
    // are only needed to tell apart the sections of a multi-file patch.
    const bool showHeaders = hunks.size() > 1;
    for (const Patch::Hunk &hunk : std::as_const(hunks)) {
        switch (hunk.type) {
        case Patch::HunkType::Add:
            if (showHeaders)
                md += QString("%1 `%2`\n\n").arg(Tr::tr("created"), hunk.path);
            md += codeFence(hunk.contents, codeLanguageFor(hunk.path)) + QStringLiteral("\n\n");
            break;
        case Patch::HunkType::Update: {
            if (showHeaders) {
                const QString title = hunk.movePath.isEmpty()
                        ? QString("%1 `%2`").arg(Tr::tr("edited"), hunk.path)
                        : QString("%1 `%2` \u2192 `%3`")
                              .arg(Tr::tr("moved"), hunk.path, hunk.movePath);
                md += title + QLatin1String("\n\n");
            }
            md += codeFence(unifiedDiffFor(hunk), QStringLiteral("diff")) + QLatin1String("\n\n");
            break;
        }
        case Patch::HunkType::Delete:
            // A deletion has no content to show - the line is the only
            // trace of it, so it always carries the file name.
            md += QString("%1 `%2`\n\n").arg(Tr::tr("deleted"), hunk.path);
            break;
        }
    }

    return md.trimmed();
}

QString ApplyPatchTool::summaryPreview(const QJsonObject &args, const QString &result, bool ok) const
{
    // The renderer shows an SVG or mermaid file as its rendered picture (the
    // write/apply_patch view has no source body to expand), so a code fence
    // of the first lines above it would be redundant.
    if (!ok)
        return {};

    QVector<Patch::Hunk> hunks;
    if (!Patch::parse(args.value("patchText").toString(), hunks).isEmpty())
        return {};

    // Suppress the preview only when every added file is a diagram file
    // (rendered as a picture, so its first lines would be redundant).
    bool hasAdd = false;
    bool allAddsAreDiagrams = true;
    for (const Patch::Hunk &hunk : hunks) {
        if (hunk.type != Patch::HunkType::Add)
            continue;
        hasAdd = true;
        const QString lang = codeLanguageFor(hunk.path);
        if (lang != QLatin1String("svg") && lang != QLatin1String("xml")
            && lang != QLatin1String("mermaid") && lang != QLatin1String("mmd"))
            allAddsAreDiagrams = false;
    }
    if (hasAdd && allAddsAreDiagrams)
        return {};
    return Tool::summaryPreview(args, result, ok);
}

QVector<SourceLocation> ApplyPatchTool::sourceLocations(const QJsonObject &args,
                                                        const QString &result,
                                                        bool ok) const
{
    Q_UNUSED(result);
    if (!ok)
        return {};
    QVector<Patch::Hunk> hunks;
    if (!Patch::parse(args.value("patchText").toString(), hunks).isEmpty())
        return {};

    QVector<SourceLocation> out;
    for (const Patch::Hunk &hunk : std::as_const(hunks)) {
        switch (hunk.type) {
        case Patch::HunkType::Add: {
            // A created file starts at its first line.
            out.append({absoluteWorkingPath(FilePath::fromUserInput(hunk.path)), 1});
            break;
        }
        case Patch::HunkType::Update: {
            // A move leaves the file at its new path; the diff locates change
            // lines in the patched file (no numbers when unreadable).
            const QString target = hunk.movePath.isEmpty() ? hunk.path : hunk.movePath;
            const FilePath file = absoluteWorkingPath(FilePath::fromUserInput(target));
            QVector<int> lines = Patch::firstChangedLines(unifiedDiffFor(hunk));
            if (lines.isEmpty())
                lines = {1};
            for (const int line : std::as_const(lines))
                out.append({file, line});
            break;
        }
        case Patch::HunkType::Delete:
            // The file is gone; there is no source location to go to.
            break;
        }
    }
    return out;
}

void ApplyPatchTool::run(const QJsonObject &args,
                         std::function<void(const QString &, bool)> done) const
{
    const QString patchText = args.value("patchText").toString().trimmed();
    if (patchText.isEmpty())
        return done(QStringLiteral("Tool error: \"patchText\" must be a non-empty string."), false);

    QVector<Patch::Hunk> hunks;
    const QString parseError = Patch::parse(patchText, hunks);
    if (!parseError.isEmpty())
        return done(QStringLiteral("apply_patch verification failed: %1").arg(parseError), false);

    struct Op
    {
        Patch::HunkType type;
        FilePath source; // file affected (update: modified, delete: removed)
        FilePath target; // where content is written (add, update, move)
        QString contents; // add and update only
        QString baseContents; // update only: content before this section
        QString display;  // path shown in the output
    };
    QVector<Op> ops;
    // Content accumulated per path (resolved FilePath, case-insensitive) for
    // files with several sections in one patch, applied on top of each other.
    QHash<FilePath, QString> pendingContents;

    // Verification phase: resolve everything and compute all new contents
    // before touching the file system, so a failed patch leaves no side effects.
    for (const Patch::Hunk &hunk : std::as_const(hunks)) {
        Op op;
        op.type = hunk.type;
        op.source = absoluteWorkingPath(FilePath::fromUserInput(hunk.path));
        op.display = hunk.path;

        switch (hunk.type) {
        case Patch::HunkType::Add: {
            // The file does not exist yet; it lands in the working directory.
            op.target = absoluteWorkingPath(FilePath::fromUserInput(hunk.path));
            op.source = op.target;
            op.contents = hunk.contents;
            if (!op.contents.isEmpty() && !op.contents.endsWith(QLatin1Char('\n')))
                op.contents += QLatin1Char('\n');
            pendingContents.insert(op.source, op.contents);
            break;
        }
        case Patch::HunkType::Delete: {
            if (!pendingContents.contains(op.source) && !op.source.isFile())
                return done(QStringLiteral("apply_patch verification failed: %1")
                                .arg(notFoundError(Tr::tr("file"),
                                                   FilePath::fromUserInput(hunk.path),
                                                   op.source)),
                            false);
            pendingContents.remove(op.source);
            break;
        }
        case Patch::HunkType::Update: {
            QString baseContents;
            if (pendingContents.contains(op.source)) {
                baseContents = pendingContents.value(op.source);
            } else {
                if (!op.source.isFile())
                    return done(QStringLiteral("apply_patch verification failed: %1")
                                    .arg(notFoundError(Tr::tr("file"),
                                                       FilePath::fromUserInput(hunk.path),
                                                       op.source)),
                                false);

                const Result<QByteArray> readRes = op.source.fileContents();
                if (!readRes)
                    return done(QStringLiteral("apply_patch verification failed: "
                                               "Failed to read file to update: %1 (%2)")
                                .arg(op.display, readRes.error()),
                                false);

                baseContents = QString::fromUtf8(readRes.value());
            }

            const QString error = Patch::applyUpdateChunks(baseContents, hunk.chunks, op.display, op.contents);
            if (!error.isEmpty())
                return done(QStringLiteral("apply_patch verification failed: %1").arg(error),
                            false);

            if (op.contents == baseContents)
                return done(QStringLiteral("apply_patch verification failed: no changes made to %1: "
                                           "the update leaves the file unchanged (the removed and "
                                           "added lines are identical).")
                                .arg(op.display),
                                false);

            if (!hunk.movePath.isEmpty()) {
                op.target = absoluteWorkingPath(FilePath::fromUserInput(hunk.movePath));
                op.display = hunk.movePath;
            } else {
                op.target = op.source;
            }
            // Keyed by the resolved target: after a move, later sections refer
            // to the new path.
            pendingContents.insert(op.target, op.contents);
            op.baseContents = baseContents;
            break;
        }
        }

        // Sandbox checks run before any side effect: reads on the source, writes on the
        // target (deletes have no target); the write check is never skipped, even in-place.
        if (const QString error = sandboxAccessError(op.source, /*isWrite=*/false);
                !error.isEmpty())
            return done(QStringLiteral("apply_patch verification failed: %1").arg(error),
                        false);
        const FilePath writeTarget = op.target.isEmpty() ? op.source : op.target;
        if (!writeTarget.isEmpty()) {
            const QString error = sandboxAccessError(writeTarget, /*isWrite=*/true);
            if (!error.isEmpty())
                return done(QStringLiteral("apply_patch verification failed: %1").arg(error),
                            false);
        }
        // A move removes the source after writing the target, so the source
        // needs write access as well, or any readable file could be deleted
        // by "moving" it into the project.
        if (!op.target.isEmpty() && op.target != op.source) {
            const QString error = sandboxAccessError(op.source, /*isWrite=*/true);
            if (!error.isEmpty())
                return done(QStringLiteral("apply_patch verification failed: %1").arg(error),
                            false);
        }

        ops.append(op);
    }

    // Write phase.  The contents are fully verified, but the writes are not
    // atomic across files - if one fails, report what was already applied.
    QStringList applied;
    auto fail = [&applied, done](const QString &message) {
        const QString prefix = applied.isEmpty()
                ? QString()
                : QStringLiteral("Patch partially applied before failing (applied: %1). ")
                      .arg(applied.join(", "));
        done(prefix + message, false);
    };

    for (const Op &op : std::as_const(ops)) {
        switch (op.type) {
        case Patch::HunkType::Add:
        case Patch::HunkType::Update: {
            const FilePath parentDir = op.target.parentDir();
            if (!parentDir.exists()) {
                const Result<> mkRes = parentDir.ensureWritableDir();
                if (!mkRes)
                    return fail(QStringLiteral("Failed to create parent directory \"%1\": %2")
                                    .arg(parentDir.toUserOutput(), mkRes.error()));
            }

            const Result<qint64> writeRes = op.target.writeFileContents(op.contents.toUtf8());
            if (!writeRes)
                return fail(QStringLiteral("Cannot write \"%1\": %2")
                                .arg(op.target.toUserOutput(), writeRes.error()));

            if (op.type == Patch::HunkType::Update && op.target != op.source) {
                const Result<> removeRes = op.source.removeFile();
                if (!removeRes)
                    return fail(QStringLiteral("Failed to delete \"%1\" after move: %2")
                                    .arg(op.source.toUserOutput(), removeRes.error()));
            }
            break;
        }
        case Patch::HunkType::Delete: {
            const Result<> removeRes = op.source.removeFile();
            if (!removeRes)
                return fail(QStringLiteral("Failed to delete \"%1\": %2")
                                .arg(op.source.toUserOutput(), removeRes.error()));
            break;
        }
        }

        const QChar letter = op.type == Patch::HunkType::Add ? QLatin1Char('A')
                          : op.type == Patch::HunkType::Delete ? QLatin1Char('D')
                                                               : QLatin1Char('M');
        applied << QStringLiteral("%1 %2").arg(letter, op.display);
    }

    QString output = Tr::tr("Success. Updated the following files:");
    for (const Op &op : std::as_const(ops)) {
        const QChar letter = op.type == Patch::HunkType::Add ? QLatin1Char('A')
                          : op.type == Patch::HunkType::Delete ? QLatin1Char('D')
                                                               : QLatin1Char('M');
        output += QStringLiteral("\n%1 %2").arg(letter, op.display);
    }

    // Show the applied changes to the model (the hunks were located by a
    // fuzzy match); added files need no diff, deleted files have none. A file
    // with several Update sections in one patch gets a single diff of the
    // whole change (original content -> final content), labeled by name.
    struct DiffEntry
    {
        QString display;
        QString base;
        QString final;
    };
    QVector<DiffEntry> diffs;
    // Keyed by the resolved target (case-insensitive), so case-variant
    // spellings of the same file are one diff entry, not two.
    QHash<FilePath, int> diffIndex;
    for (const Op &op : std::as_const(ops)) {
        if (op.type != Patch::HunkType::Update)
            continue;
        auto it = diffIndex.constFind(op.target);
        if (it == diffIndex.cend()) {
            diffIndex.insert(op.target, diffs.size());
            diffs.append({op.display, op.baseContents, op.contents});
        } else {
            diffs[*it].final = op.contents;
        }
    }
    constexpr int kMaxDiffLinesPerFile = 60;
    for (const DiffEntry &entry : std::as_const(diffs)) {
        const QString diff = Patch::unifiedDiff(Patch::normalizeForDiff(entry.base),
                                                Patch::normalizeForDiff(entry.final),
                                                3,
                                                kMaxDiffLinesPerFile);
        if (diff.isEmpty())
            continue;
        output += QStringLiteral("\n\n%1\n%2\n")
                          .arg(Tr::tr("Diff for %1:").arg(entry.display),
                               codeFence(diff, QStringLiteral("diff")));
    }
    return done(output, true);
}

} // namespace LlamaCpp
