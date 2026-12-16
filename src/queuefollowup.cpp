// A fix item compared before it's added (queuefollowup.h; docs/queue.md,
// "Before a fix item is added").

#include "queuefollowup.h"

#include "queueoverlap.h"

#include <QJsonArray>
#include <QRegularExpression>

#include <algorithm>

namespace queue {

namespace {

const QString kNoteHeading = QStringLiteral("## Checked before it was added");

QString withoutNote(const QString& spec) {
    const qsizetype at = spec.startsWith(kNoteHeading) ? 0 : spec.indexOf(QLatin1Char('\n') + kNoteHeading);
    return at < 0 ? spec : spec.left(at);
}

const QRegularExpression& pathRe() {
    static const QRegularExpression re(QStringLiteral("[\\w.-]*(?:/[\\w.-]+)+|\\b[\\w-]+\\.[a-z]{1,5}\\b"));
    return re;
}

const QRegularExpression& nameRe() {
    static const QRegularExpression re(QStringLiteral("[A-Za-z_]\\w*(?:::[A-Za-z_~]\\w*)*(\\()?"));
    return re;
}

bool camelCase(const QString& s) {
    static const QRegularExpression re(QStringLiteral("^[a-z]+\\w*[A-Z]\\w*$"));
    return re.match(s).hasMatch();
}

// A test by its name alone, whatever the sentence says.
bool testByName(const QString& name) {
    static const QRegularExpression suite(QStringLiteral("(?:Tests?|_tests?)$|^Test[A-Z]"));
    static const QRegularExpression plain(QStringLiteral("^(?:test_\\w+|test[A-Z]\\w+|Test[A-Z]\\w+|\\w+_test)$"));
    const qsizetype at = name.lastIndexOf(QLatin1String("::"));
    if (at < 0) return name.size() >= 8 && plain.match(name).hasMatch();
    const QString scope = name.left(at).section(QStringLiteral("::"), -1);
    return scope != QLatin1String("QTest") && suite.match(scope).hasMatch();
}

QString bare(const QString& test) { return test.section(QStringLiteral("::"), -1); }

void addTest(QStringList& to, const QString& test) {
    for (QString& t : to)
        if (sameTest(t, test)) {
            if (test.size() > t.size()) t = test;  // the name with its suite says more
            return;
        }
    to << test;
}

// Names of code a spec uses, for a finding that names no test.
QStringList codeNames(const QString& spec) {
    QString text = withoutNote(spec);
    text.replace(pathRe(), QStringLiteral(" "));
    QStringList out;
    for (auto m = nameRe().globalMatch(text); m.hasNext();) {
        QString n = m.next().captured(0);
        if (n.endsWith(QLatin1Char('('))) n.chop(1);
        n = bare(n);
        if (n.size() >= 8 && n != n.toUpper() && (camelCase(n) || n.contains(QLatin1Char('_'))) && !out.contains(n)) out << n;
    }
    return out;
}

bool open(const Item& it) { return it.state != State::Done && it.state != State::Dropped; }

QString whereName(const Item& it, FixedIn in) {
    if (it.state == State::Dropped) return QStringLiteral("dropped");
    if (open(it)) return QStringLiteral("queued");
    switch (in) {
    case FixedIn::Branch: return QStringLiteral("branch");
    case FixedIn::Target: return QStringLiteral("target");
    case FixedIn::Elsewhere: return QStringLiteral("elsewhere");
    case FixedIn::Unknown: break;
    }
    return QStringLiteral("unknown");
}

QString whereText(const QString& where, const Item& it, const FollowUpFacts& f) {
    const QString target = f.target.isEmpty() ? QStringLiteral("the default branch") : f.target;
    if (where == QLatin1String("queued"))
        return QStringLiteral("%1, so it's in the queue already").arg(stateName(it.state));
    if (where == QLatin1String("dropped")) return QStringLiteral("dropped by the person%1").arg(it.reason.isEmpty() ? QString() : QStringLiteral(": ") + it.reason);
    if (where == QLatin1String("branch")) return QStringLiteral("accepted, and on this branch");
    if (where == QLatin1String("target")) return QStringLiteral("accepted and on %1, but not on this branch").arg(target);
    if (where == QLatin1String("elsewhere"))
        return QStringLiteral("accepted on %1, on neither %2 nor this branch").arg(it.branch.isEmpty() ? QStringLiteral("its own branch") : it.branch, target);
    return QStringLiteral("accepted; whether %1 or this branch has it couldn't be told").arg(target);
}

QString advice(const QString& where, const FollowUpFacts& f) {
    const QString target = f.target.isEmpty() ? QStringLiteral("the default branch") : f.target;
    if (where == QLatin1String("queued")) return QStringLiteral("If it's the same failure with the same cause, leave it to that item.");
    if (where == QLatin1String("dropped")) return QStringLiteral("Don't bring it back unless something has changed: say what.");
    if (where == QLatin1String("branch"))
        return QStringLiteral("Run it again on this branch's latest commit: if it still fails, that fix didn't hold, which is worth adding.");
    if (where == QLatin1String("target"))
        return QStringLiteral("If it's the same failure, it's fixed upstream: don't fix it here again. Report that this branch needs %1 brought in (the person's "
                              "step, not yours), and the test run again after.").arg(target);
    if (where == QLatin1String("elsewhere")) return QStringLiteral("It arrives once that branch is merged: report it as waiting on that.");
    return QStringLiteral("Check its branch before adding another.");
}

}  // namespace

bool sameTest(const QString& a, const QString& b) {
    if (a == b) return true;
    if (bare(a) != bare(b)) return false;
    const bool qa = a.contains(QLatin1String("::")), qb = b.contains(QLatin1String("::"));
    return qa != qb;
}

QStringList testsIn(const QString& spec) {
    static const QRegularExpression ends(QStringLiteral("(?<=[.;!?])\\s+|\\n\\s*\\n"));
    static const QRegularExpression aboutTests(QStringLiteral("\\btests?\\b|_tests?\\b|\\bflaky\\b"), QRegularExpression::CaseInsensitiveOption);
    QStringList out;
    for (const QString& sentence : withoutNote(spec).split(ends, Qt::SkipEmptyParts)) {
        const bool about = sentence.contains(aboutTests);
        QString text = sentence;
        text.replace(pathRe(), QStringLiteral(" "));
        for (auto m = nameRe().globalMatch(text); m.hasNext();) {
            const auto one = m.next();
            QString n = one.captured(0);
            const bool call = !one.captured(1).isEmpty();
            if (call) n.chop(1);
            if (testByName(n) || (about && !call && n.size() >= 12 && camelCase(n))) addTest(out, n);
        }
    }
    return out;
}

QStringList testsOf(const Item& item) { return item.tests.isEmpty() ? testsIn(item.body) : item.tests; }

QStringList sourcesIn(const QString& spec) {
    static const QRegularExpression re(QStringLiteral("[\\w.-]+(?:/[\\w.-]+)*/[\\w-]+(?:\\.[\\w-]+)*\\.[A-Za-z]\\w{0,7}\\b"));
    static const QRegularExpression test(QStringLiteral("(?:^|[/_.-])(?:tests?|spec)(?:[/_.-]|$)"), QRegularExpression::CaseInsensitiveOption);
    QStringList out;
    const QString text = withoutNote(spec);
    for (auto m = re.globalMatch(text); m.hasNext();) {
        const auto one = m.next();
        // Not the rest of an absolute path or a URL.
        if (one.capturedStart() > 0 && QStringLiteral("/:~").contains(text.at(one.capturedStart() - 1))) continue;
        const QString path = plannedPath(one.captured(0));
        if (!path.isEmpty() && !path.contains(test) && !out.contains(path)) out << path;
    }
    return out;
}

FollowUpCheck checkFollowUp(const FollowUp& finding, const QList<Item>& items, const FollowUpFacts& facts) {
    const QStringList tests = finding.tests.isEmpty() ? testsIn(finding.spec) : finding.tests;
    const QStringList names = tests.isEmpty() ? codeNames(finding.spec) : QStringList();
    const QString plain = withoutNote(finding.spec).simplified();
    const QString reason = (finding.distinct.isEmpty() ? finding.uncertain : finding.distinct).simplified();
    auto shared = [](const QStringList& a, const QStringList& b) {
        QStringList out;
        for (const QString& x : a)
            if (std::any_of(b.cbegin(), b.cend(), [&](const QString& y) { return sameTest(x, y); })) out << x;
        return out;
    };

    QJsonArray related, commits;
    QStringList lines, ids, unanswered, short_, left, covered;
    for (const Item& it : items) {
        if (it.id == finding.fromItem) continue;
        const QStringList theirs = testsOf(it);
        const QString where = whereName(it, facts.fixedIn.value(it.id, FixedIn::Unknown));
        // A fix of work that's here is about that work: no news. One not
        // started yet, or fixed upstream only, is still a duplicate.
        if (it.id == finding.fixOf && (started(it.state) || where == QLatin1String("branch"))) continue;
        const QStringList same = shared(tests, theirs);
        QStringList common;
        if (same.isEmpty() && open(it)) {
            const QStringList code = names.isEmpty() ? QStringList() : codeNames(it.body);
            for (const QString& n : names)
                if (code.contains(n)) common << n;
            if (common.size() < 2) common.clear();
        }
        const bool sameText = !plain.isEmpty() && withoutNote(it.body).simplified() == plain;
        if (same.isEmpty() && common.isEmpty() && !sameText) {
            // Named in the spec but not what it's for: another item's.
            if (!finding.tests.isEmpty() && open(it)) {
                QStringList other;
                for (const QString& t : theirs)
                    if (plain.contains(QRegularExpression(QStringLiteral("\\b%1\\b").arg(QRegularExpression::escape(bare(t)))))) other << bare(t);
                if (!other.isEmpty()) left << QStringLiteral("%1 has %2").arg(it.id, other.join(QStringLiteral(", ")));
            }
            continue;
        }
        for (const QString& t : same)
            if (!covered.contains(t)) covered << t;
        ids << it.id;
        if (!reason.contains(QRegularExpression(QStringLiteral("\\b%1\\b").arg(it.id)))) unanswered << it.id;
        const QString what = !same.isEmpty()     ? QStringLiteral("the same test, %1").arg(same.join(QStringLiteral(", ")))
                             : sameText          ? QStringLiteral("the same text")
                                                 : QStringLiteral("the same code, %1").arg(common.mid(0, 4).join(QStringLiteral(", ")));
        // Its spec, not its title: what fails there, and why.
        QString said = withoutNote(it.body).simplified();
        if (said.size() > 800) said = said.left(800) + QStringLiteral("…");
        QJsonObject o{{QStringLiteral("id"), it.id}, {QStringLiteral("title"), it.title}, {QStringLiteral("state"), stateName(it.state)},
                      {QStringLiteral("where"), where}, {QStringLiteral("summary"), said}};
        if (!it.fixOf.isEmpty()) o[QStringLiteral("fix_of")] = it.fixOf;
        if (!same.isEmpty()) o[QStringLiteral("tests")] = QJsonArray::fromStringList(same);
        if (!common.isEmpty()) o[QStringLiteral("names")] = QJsonArray::fromStringList(common);
        related << o;
        lines << QStringLiteral("- %1%2 (%3): %4.\n  Its spec: %5\n  %6")
                     .arg(it.id, it.fixOf.isEmpty() ? QString() : QStringLiteral(", a fix of %1").arg(it.fixOf),
                          whereText(where, it, facts), what, said, advice(where, facts));
        short_ << QStringLiteral("%1 (%2): %3").arg(it.id, whereText(where, it, facts), what);
    }
    for (const UpstreamCommit& c : facts.commits) {
        const QString hash = c.commit.left(9);
        const QStringList named = shared(tests, c.tests);
        for (const QString& t : named)
            if (!covered.contains(t)) covered << t;
        QStringList does;
        if (!named.isEmpty()) does << QStringLiteral("names %1").arg(named.join(QStringLiteral(", ")));
        if (!c.files.isEmpty()) does << QStringLiteral("changes %1").arg(c.files.join(QStringLiteral(", ")));
        QJsonObject o{{QStringLiteral("commit"), c.commit}, {QStringLiteral("subject"), c.subject}};
        if (!named.isEmpty()) o[QStringLiteral("tests")] = QJsonArray::fromStringList(named);
        if (!c.files.isEmpty()) o[QStringLiteral("files")] = QJsonArray::fromStringList(c.files);
        commits << o;
        const QString line = QStringLiteral("%1 “%2”, on %3 and not on this branch, %4")
                                 .arg(hash, c.subject, facts.target, does.join(QStringLiteral(" and ")));
        lines << QStringLiteral("- %1.\n  It may be fixed there: read git show %2, and test on %3 if you can.").arg(line, hash, facts.target);
        short_ << line;
    }
    QStringList fresh;
    for (const QString& t : tests)
        if (!covered.contains(t)) fresh << t;

    FollowUpCheck out;
    if (!related.isEmpty()) out.json[QStringLiteral("related")] = related;
    if (!commits.isEmpty()) out.json[QStringLiteral("commits")] = commits;
    if (!lines.isEmpty() && !fresh.isEmpty()) out.json[QStringLiteral("new_tests")] = QJsonArray::fromStringList(fresh);
    if (!facts.unchecked.isEmpty()) out.json[QStringLiteral("unchecked")] = QJsonArray::fromStringList(facts.unchecked);

    const bool found = !lines.isEmpty();
    // A reason answers for what it names: an item added since the finder
    // looked is new to it.
    out.held = found && (reason.isEmpty() || !unanswered.isEmpty());
    if (found) {
        QStringList m;
        if (out.held && !reason.isEmpty())
            m << QStringLiteral("Not added yet: your reason doesn't say about %1, which may be the same.").arg(unanswered.join(QStringLiteral(", ")));
        else
            m << QStringLiteral("%1this may be known already.").arg(out.held ? QStringLiteral("Not added yet: ") : QString());
        m << lines;
        if (!facts.unchecked.isEmpty()) m << QStringLiteral("Not checked: %1.").arg(facts.unchecked.join(QStringLiteral("; ")));
        if (out.held) {
            const QString naming = ids.isEmpty() ? QString() : QStringLiteral(", naming %1").arg(ids.join(QStringLiteral(" and ")));
            m << QStringLiteral("Compare the failing tests and their causes, not the titles. Then:");
            m << QStringLiteral("- all of it is known: add nothing, and say so in your report or sign-off, naming what has it.");
            if (!fresh.isEmpty() && !covered.isEmpty())
                m << QStringLiteral("- part of it is: add the rest alone, with a spec for it only and --test %1 (nothing found has %2).")
                         .arg(fresh.join(QLatin1Char(',')), fresh.size() == 1 ? QStringLiteral("it") : QStringLiteral("them"));
            m << QStringLiteral("- it's another problem, or it fails with that fix in: the same command with --distinct \"<why>\"%1.").arg(naming);
            m << QStringLiteral("- you can't tell: the same command with --uncertain \"<what you saw, and why you can't tell>\"%1. It's added, "
                                "with your reason, for the person to decide.").arg(naming);
        }
        out.message = m.join(QLatin1Char('\n'));
    }

    QStringList note;
    if (!reason.isEmpty())
        note << (finding.distinct.isEmpty() ? QStringLiteral("Unconfirmed, says who found it: %1") : QStringLiteral("Not a duplicate, says who found it: %1")).arg(reason);
    for (const QString& s : short_) note << QStringLiteral("Compared with %1").arg(s);
    if (!left.isEmpty()) note << QStringLiteral("Leave these tests to the items that have them: %1").arg(left.join(QStringLiteral("; ")));
    if (!facts.unchecked.isEmpty()) note << QStringLiteral("Not checked: %1").arg(facts.unchecked.join(QStringLiteral("; ")));
    if (!note.isEmpty()) {
        if (!facts.targetCommit.isEmpty())
            note << QStringLiteral("As of %1 at %2: confirm it still fails before changing code").arg(facts.target, facts.targetCommit.left(9));
        out.note = kNoteHeading + QStringLiteral("\n\n- ") + note.join(QStringLiteral("\n- ")) + QLatin1Char('\n');
    }
    return out;
}

}  // namespace queue
