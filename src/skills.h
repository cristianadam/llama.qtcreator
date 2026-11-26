#pragma once

#include <QString>
#include <QStringList>
#include <QVector>

namespace LlamaCpp {

/*! A discovered Agent Skill (agentskills.io): a SKILL.md file with YAML
    frontmatter, or a bare Markdown file at the root of a skill directory. */
struct Skill
{
    QString name; //!< frontmatter "name", falling back to the directory/file name
    QString description; //!< frontmatter "description" (required)
    QString filePath; //!< canonical absolute path of the skill file
    QString baseDir; //!< directory containing the skill file
    QString content; //!< the Markdown body (without frontmatter)
    bool disableModelInvocation = false; //!< frontmatter "disable-model-invocation"
};

//! A non-fatal problem found while scanning (malformed file, invalid
//! metadata, name collision, ...). Invalid skills are skipped, never fatal.
struct SkillDiagnostic
{
    QString path;
    QString message;
};

struct SkillScanResult
{
    QVector<Skill> skills;
    QVector<SkillDiagnostic> diagnostics;
};

//! Expands a leading "~" to the user's home directory.
QString expandUserHome(const QString &path);

//! Discovers skills in the directories configured on the "Skills" settings
//! page and formats them for the chat system message.
class Skills
{
public:
    //! Recursively scans \a directories for skills; a directory containing
    //! SKILL.md is a skill root (no further recursion); symlinks are skipped.
    static SkillScanResult scan(const QStringList &directories);

    //! All discovered skills, enabled or not. Cached per directory list (cleared
    //! every model turn); the skill tool uses this so it and the system message agree.
    static QVector<Skill> allSkills();

    //! Skills advertised to the model: not in the DisabledSkillsList setting and
    //! not marked "disable-model-invocation". The disabled list is re-read on every call.
    static QVector<Skill> enabledSkills();

    //! Drops the scan cache.
    static void clearCache();

    //! The <available_skills> block appended to the chat system message.
    //! Empty when \a skills is empty.
    static QString formatForPrompt(const QVector<Skill> &skills);
};

} // namespace LlamaCpp
