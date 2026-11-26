#pragma once

#include <QList>
#include <QString>

namespace LlamaCpp {

//! Values for the placeholders of the "ll" locator prompts.
struct LocatorPlaceholders
{
    QString selection; //!< fenced block of the current editor selection (empty without one)
    QString file; //!< path of the current file (empty without one)
    QString line; //!< current cursor line, 1-based (empty without a text editor)
    QString diagnostics; //!< errors/warnings reported in the current file
    QString gitDiff; //!< uncommitted changes of the current file's git repository
};

//! A single error/warning mark of a document (input of formatDiagnostics()).
struct LocatorDiagnostic
{
    int line = 0; //!< 1-based line number
    QString text; //!< e.g. "Clangd: no matching function for call to ..."
};

//! Replaces the {selection}, {file}, {line}, {diagnostics} and {git_diff} placeholders
//! in \a prompt (empty when unset); values are not rescanned, so "{file}" in a selection is safe.
QString applyLocatorPlaceholders(const QString &prompt, const LocatorPlaceholders &values);

//! Builds the {diagnostics} value from the document's marks, sorted by line and
//! capped ("... and N more"); returns a "(no errors or warnings)" hint when empty.
QString formatDiagnostics(const QList<LocatorDiagnostic> &diagnostics);

//! Builds the {git_diff} value from `git status --porcelain` and `git diff`: hints for a
//! clean or failed repository, untracked files appended (git diff hides them), oversized
//! diffs truncated at a line boundary.
QString formatGitDiff(const QString &status, const QString &diff, bool gitFailed);

} // namespace LlamaCpp
