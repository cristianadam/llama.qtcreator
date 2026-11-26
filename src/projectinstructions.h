#pragma once

#include <QString>
#include <QStringList>

#include <utils/filepath.h>

namespace ProjectExplorer {
class Project;
}

namespace LlamaCpp {

//! Candidate file names for the project instructions, in priority order
//! (the first existing file in a directory wins).
QStringList projectInstructionFileNames();

//! Finds the project instructions file: candidate names are looked up in \a projectDir,
//! then walked up to the git root (a monorepo can share one file); without a git root only
//! \a projectDir is searched. Empty path when no candidate exists.
Utils::FilePath findProjectInstructionsFile(const Utils::FilePath &projectDir);

//! Loads the project instructions of \a projectDir as the text appended to the chat system
//! message: a header naming the file plus its content (BOM stripped, over 32 KB truncated);
//! empty when no file exists or it has no content.
QString loadProjectInstructions(const Utils::FilePath &projectDir);

//! True when the project instructions should be loaded for \a project: the
//! per-project setting when a project (with its llama.cpp settings) is
//! given, the global one otherwise.
bool projectInstructionsEnabled(ProjectExplorer::Project *project);

} // namespace LlamaCpp
