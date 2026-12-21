#include "proofask.h"

#include <QRegularExpression>

namespace proof {

bool asksForProof(const QString& text) {
    static const QRegularExpression re(
        QStringLiteral("\\b(show me (that )?(it|this|they|that) (works?|passes|pass)|prove (it|that|to me|this)|"
                       "proof that|with proof|show (me )?(the )?proof|demonstrate (it|that))\\b"),
        QRegularExpression::CaseInsensitiveOption);
    return re.match(text).hasMatch();
}

bool fromCortland(const QString& prompt) {
    static const QRegularExpression re(
        QStringLiteral("^\\s*(<cortland[\\s>]|You are worker \\S+ .*on task \\S+, started by its lead agent in Cortland\\.)"));
    return re.match(prompt).hasMatch();
}

QString cardNote() {
    return QStringLiteral(
        "The person asked for proof. In Cortland that means a proof card, not a rerun or pasted output. Open the "
        "cortland-panes skill (its SKILL.md is in your skills folder, under cortland-panes) and read how to send "
        "proof. Then send it with cortland-ctl proof, as JSON on stdin with \"want\": \"card\".");
}

}  // namespace proof
