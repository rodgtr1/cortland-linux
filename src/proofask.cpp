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

QString sentBackStart() { return QStringLiteral("Sent back from the proof card:"); }

QString ownWords(const QString& prompt) {
    static const QRegularExpression tag(
        QStringLiteral("<(/?)(cortland|agent-message|task-notification|system-reminder)(?=[\\s>]|$)"));
    QString own;
    qsizetype at = 0;
    for (;;) {
        const QRegularExpressionMatch open = tag.match(prompt, at);
        if (!open.hasMatch()) break;
        // An end with no start: a block's text may have run on past its end.
        if (!open.capturedView(1).isEmpty()) return {};
        const QString close = QStringLiteral("</") + open.capturedView(2) + QLatin1Char('>');
        const qsizetype end = prompt.indexOf(close, open.capturedEnd());
        if (end < 0) return {};
        // A line's end in its place, so the words around it don't join up.
        own += prompt.mid(at, open.capturedStart() - at) + QLatin1Char('\n');
        at = end + close.size();
    }
    own = (own + prompt.mid(at)).trimmed();

    // In order: taskboard::brief, verify::failurePrompt (one check, several),
    // gh::failurePrompt, gh::reviewPrompt.
    static const QRegularExpression typed(QStringLiteral(
        "^(You are worker \\S+ .*on task \\S+, started by its lead agent in Cortland\\."
        "|This project's check failed after your changes\\. Please fix it:"
        "|\\d+ of this project's checks failed after your changes\\. Please fix them:"
        "|CI checks failed on pull request #\\d+ \""
        "|Review feedback on pull request #\\d+ \")"));
    if (own.startsWith(sentBackStart()) || typed.match(own).hasMatch()) return {};
    return own;
}

bool personAsksForProof(const QString& prompt) {
    // Most prompts don't ask at all: those stop at the first check.
    return asksForProof(prompt) && asksForProof(ownWords(prompt));
}

QString cardNote() {
    return QStringLiteral(
        "The person asked for proof. In Cortland that means a proof card, not a rerun or pasted output. Open the "
        "cortland-panes skill (its SKILL.md is in your skills folder, under cortland-panes) and read how to send "
        "proof. Then send it with cortland-ctl proof, as JSON on stdin with \"want\": \"card\". ") +
           inputNote();
}

QString inputNote() {
    return QStringLiteral(
        "Pipe the JSON to cortland-ctl proof on stdin; if you need a file, put it in $CORTLAND_PROOF_DIR (writes there "
        "never ask), never in the checkout.");
}

}  // namespace proof
