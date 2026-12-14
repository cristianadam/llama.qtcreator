#include "llamathinkingsectionparser.h"

#include "llamatr.h"

namespace LlamaCpp {

namespace {
// Legacy inline thinking tags, needed only by the storage migration; split
// literals so editing pipelines cannot strip the tag pair.
const QLatin1String kLegacyStartToken("<" "think" ">");
const QLatin1String kLegacyEndToken("</" "think" ">");
} // namespace

QString ThinkingSectionParser::formatThinkingHtml(const QString &content, bool isFinished)
{
    QString statusIcon;
    QString label;

    if (isFinished) {
        statusIcon = "<span style=\"font-family: lucideicons_outline;\">Q</span>";
        label = Tr::tr("Thought Process");
    } else {
        statusIcon = "<img src=\"spinner://tool\" style=\"vertical-align: middle;\"/>";
        label = Tr::tr("Thinking");
    }

    return QStringLiteral("<details><summary>%1&nbsp;%2</summary>\n\n%3\n</details>\n")
        .arg(statusIcon, label, content);
}

ThinkingSectionParser::LegacyThinkingSplit
ThinkingSectionParser::splitLegacyThinkingSections(const QString &content)
{
    LegacyThinkingSplit res;
    int pos = 0;
    while (pos < content.size()) {
        const int start = content.indexOf(kLegacyStartToken, pos);
        if (start == -1) {
            res.visible += content.mid(pos);
            break;
        }
        res.visible += content.mid(pos, start - pos);
        const int bodyStart = start + kLegacyStartToken.size();
        const int end = content.indexOf(kLegacyEndToken, bodyStart);
        if (end == -1) {
            res.reasoning += content.mid(bodyStart); // unterminated: the rest is thinking
            pos = content.size();
        } else {
            res.reasoning += content.mid(bodyStart, end - bodyStart);
            pos = end + kLegacyEndToken.size();
        }
    }
    return res;
}

QString ThinkingSectionParser::legacyThinkingStartToken()
{
    return QString::fromLatin1(kLegacyStartToken);
}

} // namespace LlamaCpp
