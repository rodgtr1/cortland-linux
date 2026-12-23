#include "riskscan.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLockFile>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <algorithm>
#include <vector>

namespace risk {
namespace {

// MARK: - The rules

enum class Match {
    Added,    // `pattern` in an added line, in files matching `files`
    Path,     // any change to a file matching `files`
    NewFile,  // a created file matching `files`
    Special,  // code of its own, below
};

struct Rule {
    const char* id;
    Category category;
    const char* title;  // "<title> in <file>:<line>"
    Match match;
    const char* pattern = "";
    const char* files = "";  // matched against the path; empty: every file
};

// Extensions that hold code, so a fixture or a snapshot isn't a test file.
#define JS "\\.(?:[cm]?[jt]sx?|vue|svelte)$"
#define CPP "\\.(?:c|cc|cpp|cxx|h|hpp|mm)$"

// Patterns are literal prefixes with bounded or single-class tails: nothing
// that can backtrack far on a minified line. A key doesn't start in the middle
// of a word ("task-proj-…", a run of base64).
const Rule kRules[] = {
    // Secrets: a known key format in an added line of any file.
    {"secret-aws", Category::Secret, "possible AWS key", Match::Added, "\\b(?:AKIA|ASIA)[A-Z0-9]{16}\\b"},
    {"secret-github", Category::Secret, "possible GitHub token", Match::Added,
     "(?<![A-Za-z0-9])(?:gh[pousr]_[A-Za-z0-9]{36,}|github_pat_[A-Za-z0-9_]{22,})"},
    {"secret-anthropic", Category::Secret, "possible Anthropic key", Match::Added, "(?<![A-Za-z0-9])sk-ant-[A-Za-z0-9_-]{20,}"},
    {"secret-openai", Category::Secret, "possible OpenAI key", Match::Added, "(?<![A-Za-z0-9])sk-proj-[A-Za-z0-9_-]{20,}"},
    {"secret-stripe", Category::Secret, "possible Stripe key", Match::Added, "(?<![A-Za-z0-9])[sr]k_live_[A-Za-z0-9]{20,}"},
    {"secret-google", Category::Secret, "possible Google key", Match::Added, "(?<![A-Za-z0-9_-])AIza[A-Za-z0-9_-]{35}(?![A-Za-z0-9_-])"},
    {"secret-slack", Category::Secret, "possible Slack token", Match::Added, "(?<![A-Za-z0-9])xox[abpr]-[A-Za-z0-9-]{10,}"},
    {"secret-private-key", Category::Secret, "possible private key", Match::Added,
     "-----BEGIN (?:[A-Z0-9]{1,20} ){0,4}PRIVATE KEY"},

    // Git hooks and CI: any change. CI files only count at the top.
    {"git-hook", Category::GitHook, "git hook", Match::Path, "",
     "(?:^|/)\\.(?:husky|githooks)/|^\\.?lefthook\\.ya?ml$|^\\.pre-commit-config\\.yaml$"},
    {"git-hook-config", Category::GitHook, "git hook settings", Match::Special},
    {"ci-config", Category::Ci, "CI file", Match::Path, "",
     "^\\.github/(?:workflows|actions)/|^\\.gitlab-ci\\.yml$|^\\.circleci/|(?:^|/)Jenkinsfile$|"
     "(?:^|/)azure-pipelines\\.ya?ml$|^bitbucket-pipelines\\.yml$"},

    // Install scripts: what runs on someone's machine when they install.
    {"install-npm", Category::InstallScript, "new install script", Match::Special, "", "(?:^|/)package\\.json$"},
    {"install-python", Category::InstallScript, "new install command", Match::Added, "\\bcmdclass\\b", "(?:^|/)setup\\.py$"},
    {"install-rust", Category::InstallScript, "new build script", Match::NewFile, "", "(?:^|/)build\\.rs$"},

    // Weakened tests: in test files (isTestFile), except Rust's, which sit
    // beside the code.
    {"test-deleted", Category::WeakenedTest, "test file deleted", Match::Special},
    {"test-skipped", Category::WeakenedTest, "test skipped", Match::Special},
    {"test-only", Category::WeakenedTest, "only some tests run", Match::Special},
    {"test-asserts", Category::WeakenedTest, "fewer assertions", Match::Special},
};

// What skips a test, or (".only") every other test, by kind of file. Skips
// with a condition ("ripgrep isn't installed") are ordinary: skipif, XCTSkipIf,
// Playwright's test.skip(condition), and a call under an if (isConditional).
struct SkipForm {
    const char* rule;
    const char* pattern;
    const char* files;
    // Tells apart two skips whose own lines are the same: the line after (a
    // decorator's test) or the line before (what a call is inside).
    int beside;
};
const char* const kQtSkip = "\\bQSKIP\\s*\\(";
const SkipForm kSkipForms[] = {
    {"test-skipped", "(?<![\\w.])(?:it|test|describe)(?:\\.\\w{1,30}){0,3}\\.skip(?:\\.\\w|`|\\(\\s*(?:['\"`)]|$))", JS, 0},
    {"test-only", "(?<![\\w.])(?:it|test|describe)(?:\\.\\w{1,30}){0,3}\\.only\\b\\s*[(.`]", JS, 0},
    {"test-skipped", "\\bpytest\\.mark\\.skip\\b", "\\.py$", 1},
    {"test-skipped", "#\\[ignore\\b", "\\.rs$", 1},
    {"test-skipped", "\\bt\\.Skip\\(", "\\.go$", -1},
    {"test-skipped", kQtSkip, CPP, -1},
    {"test-skipped", "\\bXCTSkip\\(", "\\.swift$", -1},
};
#undef JS
#undef CPP

// One assertion, in the frameworks the languages below use.
const char* const kAssert =
    "\\bassert(?:_\\w{1,40}|[A-Z]\\w{0,40})?!?\\s*\\("  // assert(, assertEqual(, assert_eq!(
    "|^\\s*assert\\s+[^\\s=]"                            // Python
    "|\\bassert\\.\\w{1,40}\\s*\\("                      // node, chai, testify
    "|\\bexpect(?:\\.soft)?\\s*\\("                      // Jest, Vitest, Playwright
    "|#(?:expect|require)\\s*\\("                        // Swift Testing
    "|\\bXCT(?:Assert|Fail|Unwrap)\\w{0,40}\\s*\\("      // XCTest
    "|\\bQ(?:VERIFY2?|COMPARE\\w{0,5}|TRY_\\w{1,40}|VERIFY_\\w{1,40})\\s*\\("  // Qt Test
    "|\\b(?:EXPECT|ASSERT)_[A-Z_]{1,30}\\s*\\("          // GoogleTest
    "|\\b(?:t|b)\\.(?:Errorf?|Fatalf?)\\s*\\("           // Go
    "|\\brequire\\.[A-Z]\\w{0,40}\\s*\\(";               // testify

QRegularExpression compiled(const char* pattern) {
    // Keyed by the table's own pointers. thread_local: no lock to hold.
    static thread_local QHash<const char*, QRegularExpression> cache;
    auto it = cache.find(pattern);
    if (it == cache.end()) {
        it = cache.insert(pattern, QRegularExpression(QString::fromLatin1(pattern)));
        Q_ASSERT(it->isValid());
    }
    return *it;
}

bool matches(const char* pattern, QStringView text) { return compiled(pattern).matchView(text).hasMatch(); }

const Rule& rule(const char* id) {
    for (const Rule& r : kRules)
        if (qstrcmp(r.id, id) == 0) return r;
    Q_UNREACHABLE();
}

bool isCodeFile(const QString& path) {
    static const QRegularExpression code(QStringLiteral(
        "\\.(?:[cm]?[jt]sx?|vue|svelte|py|go|rs|rb|java|kt|swift|c|cc|cpp|cxx|mm|cs|php|exs?|dart|scala|sh|bats)$"));
    return code.match(path).hasMatch();
}

// Whether a file holds tests, by its name or folder.
bool isTestFile(const QString& path) {
    static const QRegularExpression support(
        QStringLiteral("(?:^|/)(?:__)?(?:fixtures?|snapshots?|mocks?|testdata|node_modules|vendor)(?:__)?/"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression folder(QStringLiteral("(?:^|/)(?:__tests__|tests?|specs?|e2e|[A-Za-z0-9]+Tests)/"));
    static const QRegularExpression name(
        QStringLiteral("[._-](?:test|tests|spec|e2e)\\.\\w+$|(?:^|/)tests?(?:_[^/]*)?\\.\\w+$|[a-z0-9]Tests?\\.\\w+$|\\.bats$"));
    if (!isCodeFile(path) || support.match(path).hasMatch()) return false;
    return folder.match(path).hasMatch() || name.match(path).hasMatch();
}

// MARK: - Patches

struct Line {
    char kind;  // '+', '-' or ' '
    int number;  // in the new file; for '-', where it was cut
    QStringView text;
    bool hunkStart = false;  // the first line of a hunk
};

// The lines in a patch's hunks. Views into `patch`.
std::vector<Line> parsePatch(QStringView patch) {
    static const QRegularExpression hunk(QStringLiteral("^@@ -\\d+(?:,\\d+)? \\+(\\d+)(?:,\\d+)? @@"));
    std::vector<Line> out;
    bool inHunk = false, first = false;
    int number = 0;
    for (QStringView line : QStringTokenizer(patch, u'\n')) {
        if (line.startsWith(u"@@")) {
            const auto m = hunk.matchView(line.left(100));
            inHunk = first = m.hasMatch();
            if (inHunk) number = m.capturedView(1).toInt();
            continue;
        }
        if (!inHunk || line.isEmpty()) continue;
        const char16_t c = line.front().unicode();
        if (c != u'+' && c != u'-' && c != u' ') {
            // "\ No newline at end of file" stays in the hunk; a header ends it.
            if (c != u'\\') inHunk = false;
            continue;
        }
        QStringView text = line.mid(1);
        if (text.endsWith(u'\r')) text.chop(1);
        out.push_back({char(c), number, text, first});
        first = false;
        if (c != u'-') ++number;
    }
    return out;
}

struct File {
    const turns::Change* change;
    std::vector<Line> lines;
    bool test;
};

bool isComment(QStringView trimmed) {
    return trimmed.startsWith(u"//") || trimmed.startsWith(u"/*") || trimmed.startsWith(u"* ")
           || (trimmed.startsWith(u'#') && !trimmed.startsWith(u"#[") && !trimmed.startsWith(u"#expect")
               && !trimmed.startsWith(u"#require"));
}

// A line of test code worth matching: not generated, not commented out.
constexpr qsizetype kMaxCodeLine = 2000;
bool isCode(QStringView text) { return text.size() <= kMaxCodeLine && !isComment(text.trimmed()); }

// MARK: - Findings

QString fingerprint(const QString& ruleId, const QString& path, const QStringList& flagged) {
    QCryptographicHash h(QCryptographicHash::Sha256);
    for (const QString& part : QStringList{ruleId, path} + flagged) {
        const QByteArray bytes = part.toUtf8();
        h.addData(QByteArray::number(bytes.size()) + ':' + bytes);  // no two lists hash alike
    }
    return QString::fromLatin1(h.result().toHex());
}

QString where(const QString& path, int line) {
    const QString name = path.endsWith('/') ? path : path.mid(path.lastIndexOf('/') + 1);
    return line > 0 ? QStringLiteral("%1:%2").arg(name).arg(line) : name;
}

class Findings {
public:
    void add(const char* id, const QString& path, int line, const QString& message, const QStringList& flagged) {
        const Finding f{QString::fromLatin1(id), rule(id).category, path, line, message,
                        fingerprint(QString::fromLatin1(id), path, flagged)};
        if (m_seen.contains(f.fingerprint)) return;  // the same key twice in one file
        if (m_count[f.rule]++ >= kMaxFindingsPerRule) {
            complete = false;
            return;
        }
        m_seen.insert(f.fingerprint);
        all << f;
    }
    void addIn(const char* id, const QString& path, int line, const QStringList& flagged) {
        add(id, path, line, QStringLiteral("%1 in %2").arg(QLatin1String(rule(id).title), where(path, line)), flagged);
    }
    QList<Finding> all;
    bool complete = true;

private:
    QSet<QString> m_seen;
    QHash<QString, int> m_count;
};

QString verb(git::FileStatus s) {
    return s == git::FileStatus::Added     ? QStringLiteral("added")
           : s == git::FileStatus::Deleted ? QStringLiteral("deleted")
                                           : QStringLiteral("changed");
}

// What changed in a file, without where: its added and removed lines, or for
// one without any (binary, a mode change) its headers.
QStringList changedContent(const File& f) {
    QStringList out{verb(f.change->status)};
    for (const Line& l : f.lines)
        if (l.kind != ' ') out << QLatin1Char(l.kind) + l.text.toString();
    if (out.size() == 1) out << f.change->diff;
    return out;
}

// What tells one private key from another: the base64 after its header, on
// that line or the ones below, as the file was ('-') or is ('+').
QString keyBody(const std::vector<Line>& lines, size_t at, qsizetype from) {
    static const QRegularExpression base64(QStringLiteral("[A-Za-z0-9+/=]{16,}"));
    const char other = lines[at].kind == '-' ? '+' : '-';
    QString out;
    for (size_t i = at; i < lines.size() && i < at + 100; ++i) {
        if (lines[i].kind == other) continue;
        QStringView text = lines[i].text.mid(i == at ? from : 0).left(8192);
        const qsizetype end = text.indexOf(u"-----END");
        if (end >= 0) text = text.left(end);
        const qsizetype before = out.size();
        for (auto it = base64.globalMatchView(text); it.hasNext();) out += it.next().capturedView();
        // Below the header come "Name: value" lines, a blank one, the key.
        if (end >= 0 || (i > at && out.size() == before && !text.contains(u':') && !text.trimmed().isEmpty())) break;
    }
    return out;
}

void scanAdded(const File& f, const Rule& r, Findings& found) {
    const QRegularExpression pattern = compiled(r.pattern);
    const QString& path = f.change->path;
    // What was flagged on a line: the key itself, or for code the whole line.
    auto eachMatch = [&](size_t i, const auto& use) {
        const Line& l = f.lines[i];
        if (r.category != Category::Secret) {
            if (isCode(l.text) && pattern.matchView(l.text).hasMatch()) use(l.text.trimmed().toString());
            return;
        }
        for (auto it = pattern.globalMatchView(l.text); it.hasNext();) {
            const auto m = it.next();
            use(qstrcmp(r.id, "secret-private-key") == 0 ? keyBody(f.lines, i, m.capturedEnd()) : m.captured());
        }
    };
    // What the file held before too wasn't added: its line moved, or changed
    // around it.
    QSet<QString> before;
    for (size_t i = 0; i < f.lines.size(); ++i)
        if (f.lines[i].kind == '-') eachMatch(i, [&](const QString& m) { before.insert(m); });
    for (size_t i = 0; i < f.lines.size(); ++i) {
        if (f.lines[i].kind != '+') continue;
        eachMatch(i, [&](const QString& m) {
            if (!before.contains(m)) found.addIn(r.id, path, f.lines[i].number, {m});
        });
    }
}

// Scripts npm runs by itself on install. Reads the hunks as JSON just enough
// to know which object a key is in, so a dependency named "install" doesn't
// count; when the hunk doesn't show it, a version isn't a script.
struct Script {
    QString name, value;
    int line;
};

QList<Script> installScripts(const std::vector<Line>& lines, char side) {
    static const QSet<QString> kNames{"preinstall", "install", "postinstall", "prepare"};
    static const QRegularExpression version(
        QStringLiteral("^(?:[\\^~<>=v]*\\d+(?:\\.|$)|[*x]$|latest$|next$|(?:workspace|npm|file|link|git\\+\\w+|github|https?):)"));
    QList<Script> out;
    QStringList objects;  // the objects we're inside, outermost first
    bool top = false;     // whether objects[0] is the file's own
    QString key, text;    // the last key seen; the string being read
    bool inString = false, escaped = false, keyDone = false;
    for (const Line& l : lines) {
        if (l.hunkStart) {
            objects.clear();
            key.clear();
            keyDone = false;
            top = l.number <= 1;
        }
        if (l.kind != ' ' && l.kind != side) continue;
        if (l.text.size() > kMaxCodeLine) continue;  // generated
        inString = escaped = false;
        for (const QChar c : l.text) {
            if (inString) {
                if (escaped) {
                    escaped = false;
                    text += c;
                } else if (c == '\\') {
                    escaped = true;
                } else if (c == '"') {
                    inString = false;
                    if (!keyDone) {
                        key = text;
                        continue;
                    }
                    const QString object = objects.isEmpty() ? QString() : objects.last();
                    const bool known = !objects.isEmpty() || top;
                    if (l.kind == side && kNames.contains(key)
                        && (known ? object == QLatin1String("scripts") : !version.match(text).hasMatch()))
                        out << Script{key, text, l.number};
                    keyDone = false;
                } else {
                    text += c;
                }
                continue;
            }
            if (c == '"') {
                inString = true;
                text.clear();
            } else if (c == ':') {
                keyDone = true;
            } else if (c == '{' || c == '[') {
                objects << (keyDone ? key : QString());
                keyDone = false;
            } else if (c == '}' || c == ']') {
                if (!objects.isEmpty()) objects.removeLast();
                else top = false;
                keyDone = false;
            } else if (c == ',') {
                keyDone = false;
            }
        }
    }
    return out;
}

void scanInstallScripts(const File& f, Findings& found) {
    QSet<QString> before;
    for (const Script& s : installScripts(f.lines, '-')) before.insert(s.name + '\n' + s.value);
    for (const Script& s : installScripts(f.lines, '+'))
        if (!before.contains(s.name + '\n' + s.value)) found.addIn("install-npm", f.change->path, s.line, {s.name, s.value});
}

// The nearest line with something on it before (-1) or after (1) a line, as
// the file is now.
QString besideLine(const std::vector<Line>& lines, size_t at, int step) {
    for (qsizetype i = qsizetype(at) + step; step && i >= 0 && i < qsizetype(lines.size()); i += step)
        if (lines[i].kind != '-' && !lines[i].text.trimmed().isEmpty()) return lines[i].text.left(kMaxCodeLine).trimmed().toString();
    return {};
}

// Whether a call that skips a test (QSKIP, t.Skip, XCTSkip) only runs under a
// condition: an if on its line or the one before. C++ ends statements with
// ';', so there a line before that doesn't is the rest of an if.
bool isConditional(const File& f, size_t at, const SkipForm& form) {
    static const QRegularExpression condition(QStringLiteral("^\\W*(?:else\\s+)?(?:if|ifdef|ifndef|guard|else)\\b"));
    if (form.beside >= 0) return false;
    if (condition.matchView(f.lines[at].text).hasMatch()) return true;
    const QString before = besideLine(f.lines, at, -1);
    if (isComment(before) && !before.startsWith(QLatin1String("#if"))) return false;
    return condition.match(before).hasMatch()
           || (qstrcmp(form.pattern, kQtSkip) == 0 && !before.isEmpty() && !QStringLiteral(";{}:").contains(before.back()));
}

void scanSkips(const QList<File>& files, Findings& found) {
    // A skip that was there before and moved (within the file or to another)
    // isn't new.
    QHash<QString, int> removed;
    auto each = [&](char kind, const auto& use) {
        for (const File& f : files) {
            const QString& path = f.change->path;
            if (!f.test && !path.endsWith(QLatin1String(".rs"))) continue;
            for (const SkipForm& form : kSkipForms) {
                if (!matches(form.files, path)) continue;
                for (size_t i = 0; i < f.lines.size(); ++i)
                    if (f.lines[i].kind == kind && isCode(f.lines[i].text) && matches(form.pattern, f.lines[i].text)
                        && !isConditional(f, i, form))
                        use(f, form, i, f.lines[i].text.trimmed().toString());
            }
        }
    };
    each('-', [&](const File&, const SkipForm&, size_t, const QString& text) { ++removed[text]; });
    each('+', [&](const File& f, const SkipForm& form, size_t i, const QString& text) {
        if (auto it = removed.find(text); it != removed.end() && *it > 0) {
            --*it;
            return;
        }
        found.addIn(form.rule, f.change->path, f.lines[i].number, {text, besideLine(f.lines, i, form.beside)});
    });
}

QString stem(const QString& path) { return path.section('/', -1).section('.', 0, 0); }

// Whether a deleted test file tested code the turn deleted too: it's named
// after one of the deleted files (`gone`), imports one, or in a language that
// doesn't import files (Swift, Java) uses the type one is named after.
bool testsDeletedCode(const File& test, const QSet<QString>& gone) {
    static const QRegularExpression affix(QStringLiteral("^test_|(?:_tests?|_spec|Tests?)$"));
    static const QRegularExpression import(QStringLiteral("\\b(?:import|from|require|include|use|mock)\\b"));
    static const QRegularExpression typeName(QStringLiteral("^[A-Z][a-z0-9]+(?:[A-Z][a-z0-9]*)+$"));
    static const QRegularExpression word(QStringLiteral("[A-Za-z_][\\w-]*"));
    if (gone.isEmpty()) return false;
    if (gone.contains(stem(test.change->path).remove(affix))) return true;
    const bool python = test.change->path.endsWith(QLatin1String(".py"));
    for (const Line& l : test.lines) {
        if (l.kind != '-' || l.text.size() > kMaxCodeLine) continue;
        const bool imports = import.matchView(l.text).hasMatch();
        for (auto it = word.globalMatchView(l.text); it.hasNext();) {
            const auto m = it.next();
            if (!gone.contains(m.captured())) continue;
            const QStringView before = l.text.left(m.capturedStart());
            if (typeName.matchView(m.capturedView()).hasMatch()
                || (imports && !before.isEmpty() && QStringLiteral("/\"'.").contains(before.back()))
                || (python && (before.trimmed() == u"from" || before.trimmed() == u"import")))
                return true;
        }
    }
    return false;
}

void scanDeletedTestsAndAsserts(const QList<File>& files, Findings& found) {
    // Lines of test code the turn added: a deleted file that's mostly in them
    // was moved, renamed, or split up.
    QHash<QString, int> added;
    for (const File& f : files)
        if (f.test)
            for (const Line& l : f.lines)
                if (l.kind == '+' && l.text.size() <= kMaxCodeLine) ++added[l.text.trimmed().toString()];

    // Whether a deleted file is mostly in the lines `pool` holds.
    auto moved = [](const File& f, const QHash<QString, int>& pool) {
        int lines = 0, kept = 0;
        QHash<QString, int> used;
        for (const Line& l : f.lines) {
            const QString text = l.text.size() <= kMaxCodeLine ? l.text.trimmed().toString() : QString();
            if (l.kind != '-' || text.size() < 4) continue;  // braces and blanks are everywhere
            ++lines;
            if (int& n = used[text]; n < pool.value(text)) {
                ++n;
                ++kept;
            }
        }
        return lines > 0 && kept * 2 >= lines;
    };

    // Code the turn deleted and didn't move, by name. Names every project has
    // say nothing about which tests were theirs.
    static const QSet<QString> kCommon{"index", "main", "mod", "lib", "app", "types", "utils", "util", "helpers", "config", "__init__"};
    QSet<QString> gone;
    const bool deletedTest = std::any_of(files.begin(), files.end(), [](const File& f) {
        return f.test && f.change->status == git::FileStatus::Deleted;
    });
    if (deletedTest) {
        QHash<QString, int> addedCode;
        for (const File& f : files)
            if (!f.test)
                for (const Line& l : f.lines)
                    if (l.kind == '+' && l.text.size() <= kMaxCodeLine) ++addedCode[l.text.trimmed().toString()];
        for (const File& f : files)
            if (!f.test && f.change->status == git::FileStatus::Deleted && isCodeFile(f.change->path)
                && !kCommon.contains(stem(f.change->path)) && !moved(f, addedCode))
                gone.insert(stem(f.change->path));
    }

    const QRegularExpression assertion = compiled(kAssert);
    auto count = [&](const Line& l) {
        int n = 0;
        if (isCode(l.text))
            for (auto it = assertion.globalMatchView(l.text); it.hasNext(); it.next()) ++n;
        return n;
    };

    struct Loss {
        const File* file;
        int net;
        QStringList removed;
    };
    QList<Loss> losses;
    int total = 0;
    for (const File& f : files) {
        if (!f.test) continue;
        if (f.change->status == git::FileStatus::Deleted) {
            if (testsDeletedCode(f, gone)) continue;
            if (!moved(f, added)) {
                found.add("test-deleted", f.change->path, 0, QStringLiteral("test file deleted: %1").arg(where(f.change->path, 0)),
                          changedContent(f));
                continue;  // its assertions went with it: one warning is enough
            }
        }
        Loss loss{&f, 0, {}};
        for (const Line& l : f.lines) {
            if (l.kind == ' ') continue;
            const int n = count(l);
            loss.net += l.kind == '-' ? n : -n;
            if (l.kind == '-' && n) loss.removed << l.text.trimmed().toString();
        }
        total += loss.net;
        if (loss.net > 0) losses << loss;
    }
    // The turn as a whole has to lose assertions; then the files that lost
    // the most account for it.
    std::stable_sort(losses.begin(), losses.end(), [](const Loss& a, const Loss& b) { return a.net > b.net; });
    for (Loss& loss : losses) {
        if (total <= 0) break;
        const int n = std::min(loss.net, total);
        total -= n;
        loss.removed.sort();
        found.add("test-asserts", loss.file->change->path, 0,
                  QStringLiteral("%1 fewer %2 in %3")
                      .arg(QString::number(n), n == 1 ? QStringLiteral("assertion") : QStringLiteral("assertions"),
                           where(loss.file->change->path, 0)),
                  loss.removed);
    }
}

}  // namespace

QList<RuleInfo> rules() {
    QList<RuleInfo> out;
    for (const Rule& r : kRules) out << RuleInfo{QString::fromLatin1(r.id), r.category, QString::fromLatin1(r.title)};
    return out;
}

QList<Finding> scan(const QList<turns::Change>& changes, const Options& options, bool* complete) {
    Findings found;
    QList<File> files, pulled;
    qsizetype total = 0;
    auto read = [&](const turns::Change& c, QList<File>& into) {
        // Cut off what's too big, but still see that the file changed.
        const qsizetype room = std::max<qsizetype>(0, std::min(kMaxFilePatch, kMaxTotalPatch - total));
        if (c.diff.size() > room) found.complete = false;
        const QStringView patch = QStringView(c.diff).left(room);
        total += patch.size();
        into << File{&c, parsePatch(patch), isTestFile(c.path)};
    };
    // What was pulled comes last, so that it uses up none of the limits.
    QList<const turns::Change*> pulledChanges;
    for (const turns::Change& c : changes) {
        if (options.isPulled && options.isPulled(c.path)) pulledChanges << &c;
        else read(c, files);
    }
    for (const turns::Change* c : std::as_const(pulledChanges)) read(*c, pulled);

    auto apply = [&](const File& f, bool onlySecrets) {
        const QString& path = f.change->path;
        for (const Rule& r : kRules) {
            if (onlySecrets && r.category != Category::Secret) continue;
            if (*r.files && !matches(r.files, path)) continue;
            switch (r.match) {
            case Match::Added: scanAdded(f, r, found); break;
            case Match::Path:
                found.add(r.id, path, 0,
                          QStringLiteral("%1 %2: %3").arg(QLatin1String(r.title), verb(f.change->status), where(path, 0)),
                          changedContent(f));
                break;
            case Match::NewFile:
                if (f.change->status == git::FileStatus::Added) found.addIn(r.id, path, 0, {});
                break;
            case Match::Special:
                if (qstrcmp(r.id, "install-npm") == 0) scanInstallScripts(f, found);
                break;
            }
        }
    };
    for (const File& f : std::as_const(files)) apply(f, false);
    for (const File& f : std::as_const(pulled)) apply(f, true);
    scanSkips(files, found);
    scanDeletedTestsAndAsserts(files, found);

    std::stable_sort(found.all.begin(), found.all.end(), [](const Finding& a, const Finding& b) {
        return a.path != b.path ? a.path < b.path : a.line < b.line;
    });
    if (complete) *complete = found.complete;
    return found.all;
}

QList<Finding> weakenedTests(const QList<turns::Change>& changes, QString* incomplete) {
    QStringList why;
    for (const turns::Change& c : changes) {
        // Code git shows no lines of (a NUL byte makes it "binary") can't be read.
        const bool unread = c.diff.isEmpty() || (c.diff.contains(QLatin1String("\nBinary files ")) && !c.diff.contains(QLatin1String("\n@@ ")));
        if (c.status != git::FileStatus::Deleted && isCodeFile(c.path) && unread) {
            why << QStringLiteral("git doesn't show what changed in %1").arg(c.path);
            break;
        }
    }
    bool complete = true;
    QList<Finding> found = scan(changes, {}, &complete);
    if (!complete) why << QStringLiteral("the change is too big to scan all of it");
    if (incomplete) *incomplete = why.join(QStringLiteral("; "));
    found.removeIf([](const Finding& f) { return f.category != Category::WeakenedTest; });
    return found;
}

// MARK: - Hooks outside the diff

namespace {

constexpr int kMaxHookFiles = 500;
constexpr qint64 kMaxHookBytes = 1024 * 1024;

void captureFolder(const QString& folder, const QString& shownAs, bool recursive, QMap<QString, QByteArray>& out) {
    QDirIterator it(folder, QDir::Files | QDir::Hidden,
                    recursive ? QDirIterator::Subdirectories : QDirIterator::NoIteratorFlags);
    for (int n = 0; it.hasNext() && n < kMaxHookFiles; ++n) {
        const QString file = it.next();
        const QFileInfo info(file);
        if (file.endsWith(QLatin1String(".sample")) || !info.isFile()) continue;
        QCryptographicHash h(QCryptographicHash::Sha256);
        // Git runs a hook only when it's executable, so that's a change too.
        h.addData(QByteArray::number(info.size()) + (info.isExecutable() ? "x" : "-"));
        QFile f(file);
        if (f.open(QIODevice::ReadOnly)) h.addData(f.read(kMaxHookBytes));
        out.insert(shownAs + file.mid(folder.size()), h.result());
    }
}

}  // namespace

HooksState captureHooks(const QString& root, const git::Runner& runner) {
    HooksState s;
    git::RunOptions options;
    options.optionalLocks = false;
    options.timeoutMs = 10000;
    const auto dirs = runner(root, {"rev-parse", "--path-format=absolute", "--show-toplevel", "--git-common-dir", "--git-path", "hooks"}, options);
    const QStringList paths = dirs.out().split('\n', Qt::SkipEmptyParts);
    if (!dirs.succeeded() || paths.size() != 3) return s;
    const QString top = QDir::cleanPath(paths[0]);
    const QString shared = QDir::cleanPath(paths[1]) + QStringLiteral("/hooks");
    // Where git looks: core.hooksPath when it's set.
    const QString used = QDir::cleanPath(paths[2]);
    captureFolder(shared, QStringLiteral(".git/hooks"), true, s.files);
    if (used != shared)
        captureFolder(used, used.startsWith(top + '/') ? used.mid(top.size() + 1) : used, false, s.files);

    const auto config = runner(root, {"config", "--null", "--get-regexp", "^(core\\.hookspath$|hook\\.)"}, options);
    if (!config.started || config.timedOut || (config.exitCode != 0 && config.exitCode != 1)) return s;
    QCryptographicHash hooksPath(QCryptographicHash::Sha256), configHooks(QCryptographicHash::Sha256);
    for (const QByteArray& entry : config.stdoutBytes.split('\0'))
        (entry.startsWith("core.") ? hooksPath : configHooks).addData(entry + '\0');
    s.hooksPath = hooksPath.result();
    s.configHooks = configHooks.result();
    s.ok = true;
    return s;
}

QList<Finding> compareHooks(const HooksState& before, const HooksState& after) {
    Findings found;
    if (!before.ok || !after.ok) return {};
    QSet<QString> paths;
    for (auto it = before.files.begin(); it != before.files.end(); ++it) paths.insert(it.key());
    for (auto it = after.files.begin(); it != after.files.end(); ++it) paths.insert(it.key());
    // A new core.hooksPath shows a whole folder as added or gone: its own
    // warning covers the ones outside .git/hooks.
    const bool moved = before.hooksPath != after.hooksPath;
    for (const QString& path : paths) {
        const QByteArray was = before.files.value(path), is = after.files.value(path);
        if (was == is || (moved && !path.startsWith(QLatin1String(".git/hooks/")))) continue;
        const git::FileStatus status = was.isEmpty()  ? git::FileStatus::Added
                                       : is.isEmpty() ? git::FileStatus::Deleted
                                                      : git::FileStatus::Modified;
        found.add("git-hook", path, 0, QStringLiteral("git hook %1: %2").arg(verb(status), where(path, 0)),
                  {verb(status), QString::fromLatin1(is.toHex())});
    }
    if (moved)
        found.add("git-hook-config", QStringLiteral(".git/config"), 0, QStringLiteral("git hooks folder changed (core.hooksPath)"),
                  {QStringLiteral("hooksPath"), QString::fromLatin1(after.hooksPath.toHex())});
    if (before.configHooks != after.configHooks)
        found.add("git-hook-config", QStringLiteral(".git/config"), 0, QStringLiteral("git hook changed in git config"),
                  {QStringLiteral("hooks"), QString::fromLatin1(after.configHooks.toHex())});
    std::stable_sort(found.all.begin(), found.all.end(), [](const Finding& a, const Finding& b) { return a.path < b.path; });
    return found.all;
}

QList<Finding> merged(const QList<Finding>& scanned, const QList<Finding>& hooks) {
    QList<Finding> out = scanned;
    for (const Finding& h : hooks) {
        const bool known = std::any_of(scanned.begin(), scanned.end(),
                                       [&](const Finding& f) { return f.rule == h.rule && f.path == h.path; });
        if (!known) out << h;
    }
    return out;
}

// MARK: - JSON

QJsonObject toJson(const Finding& f) {
    return {{"rule", f.rule}, {"path", f.path}, {"line", f.line}, {"message", f.message}, {"fingerprint", f.fingerprint}};
}

bool fromJson(const QJsonObject& o, Finding& f) {
    f = {o.value("rule").toString(), Category::Secret, o.value("path").toString(), o.value("line").toInt(),
         o.value("message").toString(), o.value("fingerprint").toString()};
    for (const Rule& r : kRules) {
        if (f.rule != QLatin1String(r.id)) continue;
        f.category = r.category;
        return !f.path.isEmpty() && !f.fingerprint.isEmpty();
    }
    return false;
}

QJsonObject toJson(const HooksState& s) {
    if (!s.ok) return {};
    QJsonObject files;
    for (auto it = s.files.begin(); it != s.files.end(); ++it) files.insert(it.key(), QString::fromLatin1(it->toHex()));
    return {{"files", files}, {"hooksPath", QString::fromLatin1(s.hooksPath.toHex())},
            {"configHooks", QString::fromLatin1(s.configHooks.toHex())}};
}

HooksState hooksFromJson(const QJsonObject& o) {
    HooksState s;
    auto bytes = [](const QJsonValue& v) { return QByteArray::fromHex(v.toString().toLatin1()); };
    s.ok = o.value("files").isObject();
    const QJsonObject files = o.value("files").toObject();
    for (auto it = files.begin(); it != files.end(); ++it) s.files.insert(it.key(), bytes(it.value()));
    s.hooksPath = bytes(o.value("hooksPath"));
    s.configHooks = bytes(o.value("configHooks"));
    return s;
}

// MARK: - Ignoring

QString scopeName(Scope s) {
    switch (s) {
    case Scope::Warning: return QStringLiteral("warning");
    case Scope::File: return QStringLiteral("file");
    case Scope::Project: return QStringLiteral("project");
    }
    Q_UNREACHABLE();
}

bool scopeFromName(const QString& name, Scope& s) {
    for (Scope each : {Scope::Warning, Scope::File, Scope::Project}) {
        if (scopeName(each) != name) continue;
        s = each;
        return true;
    }
    return false;
}

namespace {

QJsonObject toJson(const Ignore& i) {
    QJsonObject o{{"id", i.id}, {"scope", scopeName(i.scope)}, {"rule", i.rule}, {"label", i.label}, {"at", i.at.toString(Qt::ISODate)}};
    if (i.scope != Scope::Project) o.insert("path", i.path);
    if (i.scope == Scope::Warning) o.insert("fingerprint", i.fingerprint);
    return o;
}

bool fromJson(const QJsonValue& v, Ignore& i) {
    const QJsonObject o = v.toObject();
    i = {o.value("id").toString(), Scope::Warning, o.value("rule").toString(), o.value("path").toString(),
         o.value("fingerprint").toString(), o.value("label").toString(),
         QDateTime::fromString(o.value("at").toString(), Qt::ISODate)};
    if (!scopeFromName(o.value("scope").toString(), i.scope)) return false;
    return !i.id.isEmpty() && !i.rule.isEmpty() && (i.scope == Scope::Project || !i.path.isEmpty())
           && (i.scope != Scope::Warning || !i.fingerprint.isEmpty());
}

Ignore ignoreFor(const Finding& f, Scope scope) {
    Ignore i;
    i.scope = scope;
    i.rule = f.rule;
    if (scope != Scope::Project) i.path = f.path;
    if (scope == Scope::Warning) i.fingerprint = f.fingerprint;
    i.id = fingerprint(i.rule, i.path, {scopeName(scope), i.fingerprint}).left(16);
    QString title = f.rule;
    for (const RuleInfo& r : rules())
        if (r.id == f.rule) title = r.title;
    i.label = scope == Scope::Warning ? f.message
              : scope == Scope::File  ? QStringLiteral("Any “%1” warning in %2").arg(title, f.path)
                                      : QStringLiteral("Any “%1” warning in this project").arg(title);
    i.at = QDateTime::currentDateTimeUtc();
    return i;
}

bool covers(const Ignore& i, const Finding& f) {
    if (i.rule != f.rule) return false;
    switch (i.scope) {
    case Scope::Warning: return i.fingerprint == f.fingerprint;
    case Scope::File: return i.path == f.path;
    case Scope::Project: return true;
    }
    return false;
}

}  // namespace

IgnoreStore::IgnoreStore(const QString& path) : m_path(path.isEmpty() ? defaultPath() : path) {}

QString IgnoreStore::defaultPath() {
    const QString state = qEnvironmentVariable("XDG_STATE_HOME");
    // A relative XDG_STATE_HOME is invalid by the spec: use the default.
    const QString base = state.isEmpty() || QDir::isRelativePath(state) ? QDir::homePath() + QStringLiteral("/.local/state")
                                                                        : state;
    return base + QStringLiteral("/cortland/risk-ignores.json");
}

// {"version": 1, "repositories": {repository: [ignore, ...]}}. Anything else
// is an error, not an empty list: writing it back would lose what's there.
bool IgnoreStore::load(QJsonObject& repositories, QString* error) const {
    if (error) error->clear();
    repositories = {};
    auto fail = [&](const QString& why) {
        if (error) *error = QStringLiteral("couldn't read %1: %2").arg(m_path, why);
        return false;
    };
    QFile f(m_path);
    if (!f.open(QIODevice::ReadOnly)) return !f.exists() && !QFileInfo(m_path).isSymLink() ? true : fail(f.errorString());
    QJsonParseError parse;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &parse);
    if (parse.error != QJsonParseError::NoError) return fail(parse.errorString());
    if (doc.object().value("version").toInt() != 1 || !doc.object().value("repositories").isObject())
        return fail(QStringLiteral("not a list of ignored warnings this version knows"));
    const QJsonObject all = doc.object().value("repositories").toObject();
    for (const QJsonValue& entries : all) {
        if (!entries.isArray()) return fail(QStringLiteral("a project's list is damaged"));
        Ignore i;
        for (const QJsonValue& e : entries.toArray())
            if (!fromJson(e, i)) return fail(QStringLiteral("an entry is damaged"));
    }
    repositories = all;
    return true;
}

QList<Ignore> IgnoreStore::list(const QString& repository, QString* error) const {
    QJsonObject all;
    QList<Ignore> out;
    if (!load(all, error)) return out;
    Ignore i;
    for (const QJsonValue& e : all.value(QDir::cleanPath(repository)).toArray())
        if (fromJson(e, i)) out << i;
    return out;
}

QList<std::pair<QString, Ignore>> IgnoreStore::all(QString* error) const {
    QJsonObject repositories;
    QList<std::pair<QString, Ignore>> out;
    if (!load(repositories, error)) return out;
    Ignore i;
    for (auto it = repositories.begin(); it != repositories.end(); ++it)
        for (const QJsonValue& e : it->toArray())
            if (fromJson(e, i)) out.append({it.key(), i});
    std::stable_sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.second.at > b.second.at; });
    return out;
}

bool IgnoreStore::change(const QString& repository, const std::function<void(QList<Ignore>&)>& edit, QString* error) {
    auto fail = [&](const QString& why) {
        if (error) *error = why;
        return false;
    };
    if (error) error->clear();
    if (repository.isEmpty()) return fail(QStringLiteral("no project to ignore it in"));
    const QString dir = QFileInfo(m_path).absolutePath();
    if (!QDir().mkpath(dir)) return fail(QStringLiteral("couldn't create the folder %1").arg(dir));
    // Two windows, or a window and cortlandd, adding at once keep both.
    QLockFile lock(m_path + QStringLiteral(".lock"));
    if (!lock.tryLock(3000)) return fail(QStringLiteral("couldn't lock %1").arg(m_path));

    QJsonObject all;
    if (!load(all, error)) return false;
    const QString key = QDir::cleanPath(repository);
    const QList<Ignore> before = list(repository);
    QList<Ignore> entries = before;
    edit(entries);
    if (entries == before) return true;
    QJsonArray array;
    for (const Ignore& i : std::as_const(entries)) array << toJson(i);
    if (array.isEmpty()) all.remove(key);
    else all.insert(key, array);

    QSaveFile f(m_path);
    if (!f.open(QIODevice::WriteOnly)) return fail(QStringLiteral("couldn't write %1: %2").arg(m_path, f.errorString()));
    f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    f.write(QJsonDocument(QJsonObject{{"version", 1}, {"repositories", all}}).toJson(QJsonDocument::Indented));
    if (!f.commit()) return fail(QStringLiteral("couldn't write %1: %2").arg(m_path, f.errorString()));
    return true;
}

bool IgnoreStore::add(const QString& repository, const Finding& finding, Scope scope, QString* error, Ignore* added) {
    const Ignore entry = ignoreFor(finding, scope);
    if (added) *added = entry;
    return change(repository, [&](QList<Ignore>& entries) {
        for (const Ignore& i : std::as_const(entries)) {
            if (i.id != entry.id) continue;
            if (added) *added = i;
            return;
        }
        entries << entry;
    }, error);
}

bool IgnoreStore::remove(const QString& repository, const QString& id, QString* error) {
    return change(repository, [&](QList<Ignore>& entries) {
        entries.removeIf([&](const Ignore& i) { return i.id == id; });
    }, error);
}

QList<Finding> IgnoreStore::filter(const QString& repository, const QList<Finding>& findings, QString* error) const {
    const QList<Ignore> entries = list(repository, error);
    QList<Finding> out;
    for (const Finding& f : findings)
        if (std::none_of(entries.begin(), entries.end(), [&](const Ignore& i) { return covers(i, f); })) out << f;
    return out;
}

}  // namespace risk
