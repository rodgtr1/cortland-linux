#include "approvals.h"

#include "pathutil.h"
#include "textdiff.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>

#include <filesystem>

namespace approval {
namespace {

// A glob as a regex body, without anchors.
QString regexBody(const QString& pattern) {
    QString out;
    for (int i = 0; i < pattern.size(); ++i) {
        const QChar c = pattern[i];
        if (c == '*') {
            if (i + 1 < pattern.size() && pattern[i + 1] == '*') {
                // ** spans separators only as a whole segment; foo**bar is a
                // within-segment wildcard, so it can't widen across folders.
                const bool before = i == 0 || pattern[i - 1] == '/';
                const bool after = i + 2 >= pattern.size() || pattern[i + 2] == '/';
                if (before && after) {
                    out += ".*";
                    i += 1;
                    if (i + 1 < pattern.size() && pattern[i + 1] == '/') ++i;
                    continue;
                }
                out += "[^/]*";
                ++i;
                continue;
            }
            out += "[^/]*";
        } else if (c == '?') {
            out += "[^/]";
        } else {
            out += QRegularExpression::escape(QString(c));
        }
    }
    return out;
}

} // namespace

QString canonical(const QString& path) {
    const QString expanded = pathutil::expandHome(path);
    if (!expanded.startsWith('/')) return expanded;
    // One component at a time, as the kernel does: `link/..` is the parent of
    // where the link leads, not of the link. What isn't there yet (a new file,
    // also through a link to it) is kept as written.
    QStringList left = expanded.split('/', Qt::SkipEmptyParts);
    QString at;  // resolved so far; empty is the root
    int links = 0;
    while (!left.isEmpty()) {
        const QString part = left.takeFirst();
        if (part == QLatin1String(".")) continue;
        if (part == QLatin1String("..")) {
            at.truncate(qMax<qsizetype>(0, at.lastIndexOf('/')));
            continue;
        }
        const QString next = at + '/' + part;
        // Links that lead to each other can't be written; the count ends it.
        std::error_code error;
        const auto target = links < 40 ? std::filesystem::read_symlink(QFile::encodeName(next).toStdString(), error)
                                       : std::filesystem::path();
        if (error || target.empty()) {
            at = next;
            continue;
        }
        ++links;
        const QString to = QFile::decodeName(QByteArray::fromStdString(target.string()));
        if (to.startsWith('/')) at.clear();
        left = to.split('/', Qt::SkipEmptyParts) + left;
    }
    return at.isEmpty() ? QStringLiteral("/") : at;
}

QStringList readings(const QString& path) {
    const QString onDisk = canonical(path);
    const QString asText = canonical(QDir::cleanPath(pathutil::expandHome(path)));
    return onDisk == asText ? QStringList{onDisk} : QStringList{onDisk, asText};
}

bool isAmbiguous(const QString& path) { return readings(path).size() > 1; }

bool isWithin(const QString& path, const QString& root) { return pathutil::isWithin(path, root); }

GlobResult globMatch(const QString& pattern, const QString& canonicalPath, bool caseInsensitive) {
    if (pattern.trimmed().isEmpty()) return GlobResult::NoMatch;
    const QString p = pathutil::expandHome(pattern.trimmed());
    const QString prefix = p.startsWith('/') ? "^" : "(^|/)";
    QRegularExpression re(prefix + regexBody(p) + "$",
                          caseInsensitive ? QRegularExpression::CaseInsensitiveOption : QRegularExpression::NoPatternOption);
    if (!re.isValid()) return GlobResult::Invalid;
    return re.match(canonicalPath).hasMatch() ? GlobResult::Match : GlobResult::NoMatch;
}

bool isOverBroad(const QString& pattern) {
    if (pattern.trimmed().isEmpty()) return true;
    for (const char* probe : {"/a", "/z/y/x/w.txt", "/home/nobody/.env", "/etc/hosts"})
        if (globMatch(pattern, QString::fromLatin1(probe), false) != GlobResult::Match) return false;
    return true;
}

std::optional<Remember> parseRemember(const QString& text) {
    if (text.isEmpty() || text == "none") return Remember::None;
    if (text == "file") return Remember::File;
    if (text == "folder") return Remember::Folder;
    if (text == "session") return Remember::Session;
    return std::nullopt;
}

void SessionApprovals::record(Remember scope, const QString& path) {
    const QString c = canonical(path);
    switch (scope) {
    case Remember::File: files.insert(c); break;
    case Remember::Folder: folders << QFileInfo(c).absolutePath(); break;
    case Remember::Session: sessionWide = true; break;
    case Remember::None: break;
    }
}

bool SessionApprovals::allows(const QString& path) const {
    if (sessionWide) return true;
    const QString c = canonical(path);
    if (files.contains(c)) return true;
    for (const QString& f : folders)
        if (isWithin(c, f)) return true;
    return false;
}

bool isAlwaysAsk(const QString& path, const Policy& policy) {
    const QString c = canonical(path);
    // Case-insensitive, and a pattern that fails to compile counts as a
    // match: this is the security override, so every doubt means asking.
    for (const QString& pattern : policy.alwaysAsk)
        if (globMatch(pattern, c, true) != GlobResult::NoMatch) return true;
    return false;
}

Global globalFor(const QString& mode) {
    if (mode == QLatin1String("ask")) return Global::Ask;
    return mode == QLatin1String("bypass") ? Global::FullAccess : Global::AutoProject;
}

QString projectRoot(const QString& folder, const QString& home) {
    const QString start = canonical(folder);
    if (!start.startsWith('/')) return {};
    const QString homeRoot = canonical(home);
    // The home folder, or one that holds it (/home, /).
    auto tooWide = [&](const QString& dir) { return dir == QLatin1String("/") || isWithin(homeRoot, dir); };
    for (QString dir = start; dir != QLatin1String("/"); dir = QFileInfo(dir).path())
        if (!tooWide(dir) && QFileInfo::exists(dir + QStringLiteral("/.git"))) return dir;
    return tooWide(start) ? QString() : start;
}

bool inProofDir(const QString& path, const QString& proofDir) { return path != proofDir && isWithin(path, proofDir); }

QString reasonName(Reason reason) {
    switch (reason) {
    case Reason::None: break;
    case Reason::Ambiguous: return QStringLiteral("ambiguous");
    case Reason::AlwaysAsk: return QStringLiteral("always_ask");
    case Reason::AskMode: return QStringLiteral("ask_mode");
    case Reason::OutsideProject: return QStringLiteral("outside_project");
    case Reason::NoProject: return QStringLiteral("no_project");
    }
    return {};
}

Ruling decide(const QString& path, const Policy& policy, const SessionApprovals& session,
              const QString& worktreeRoot, const QString& sandboxRoot, const Project& project,
              const QString& proofDir) {
    if (isAmbiguous(path)) return {Decision::Ask, Reason::Ambiguous};
    const QString c = canonical(path);
    if (inProofDir(c, proofDir)) return {Decision::Allow};
    if (isAlwaysAsk(c, policy)) return {Decision::Ask, Reason::AlwaysAsk};
    if (session.allows(c)) return {Decision::Allow};
    // The sandbox already confines the agent to its workspace, so an edit
    // there is one it could make anyway.
    if (policy.sandboxAutoApprove && !sandboxRoot.isEmpty() && isWithin(c, canonical(sandboxRoot)))
        return {Decision::Allow};
    if (policy.worktreeAutoApprove && !worktreeRoot.isEmpty() && isWithin(c, canonical(worktreeRoot)))
        return {Decision::Allow};
    // auto_allow grants silence, so it fails the other way: case-sensitive
    // (Linux paths are), and over-broad or broken patterns are ignored.
    for (const QString& pattern : policy.autoAllow) {
        if (isOverBroad(pattern)) {
            qWarning().noquote() << "Ignoring over-broad auto_allow pattern:" << pattern;
            continue;
        }
        if (globMatch(pattern, c, false) == GlobResult::Match) return {Decision::Allow};
    }
    if (policy.global == Global::FullAccess) return {Decision::Allow};
    if (policy.global == Global::Ask) return {Decision::Ask, Reason::AskMode};
    if (project.anywhere) return {Decision::Allow};
    for (const QString& root : project.roots)
        if (!root.isEmpty() && isWithin(c, canonical(root))) return {Decision::Allow};
    const QString root = project.roots.value(0);
    if (root.isEmpty()) return {Decision::Ask, Reason::NoProject};
    return {Decision::Ask, Reason::OutsideProject, QFileInfo(canonical(root)).fileName()};
}

} // namespace approval

// --- desk ------------------------------------------------------------------------------

ApprovalDesk::ApprovalDesk(QObject* parent) : QObject(parent) {}

approval::Ruling ApprovalDesk::decideFor(const QString& paneId, const QString& path, const QString& callerPane) const {
    const QString root = m_policy.worktreeAutoApprove && m_worktreeRoot ? m_worktreeRoot(paneId) : QString();
    const QString sandbox = m_policy.sandboxAutoApprove && m_sandboxRoot ? m_sandboxRoot(paneId) : QString();
    const approval::Project project = m_policy.global == approval::Global::AutoProject && m_project
                                          ? m_project(paneId)
                                          : approval::Project();
    return approval::decide(path, m_policy, m_session.value(paneId), root, sandbox, project,
                            m_proofDir && !callerPane.isEmpty() ? m_proofDir(callerPane) : QString());
}

int ApprovalDesk::request(const QString& paneId, const QString& path, const QString& oldText, const QString& newText,
                          Completion completion, bool mustAsk, const QString& callerPane,
                          std::function<void()> unanswered) {
    const approval::Ruling ruling = mustAsk ? approval::Ruling{approval::Decision::Ask, approval::Reason::Ambiguous, {}}
                                            : decideFor(paneId, path, callerPane);
    if (ruling.decision == approval::Decision::Allow) {
        emit decision(0, paneId, path, "accepted");
        completion(true);
        return 0;
    }
    const int id = m_nextId++;
    const bool hadParked = countForPane(paneId) > 0;
    m_entries.append({id, paneId, path, oldText, newText,
                      ruling.reason == approval::Reason::Ambiguous || ruling.reason == approval::Reason::AlwaysAsk,
                      ruling.reason, ruling.project, callerPane,
                      std::move(completion), std::move(unanswered)});
    emit decision(id, paneId, path, "pending");
    if (!paneId.isEmpty() && !hadParked) emit parkedChanged(paneId, true);
    emit pendingChanged();
    return id;
}

void ApprovalDesk::finish(int index, bool accepted) {
    Entry e = m_entries.takeAt(index);
    emit decision(e.id, e.paneId, e.path, accepted ? "accepted" : "rejected");
    if (!e.paneId.isEmpty() && countForPane(e.paneId) == 0) emit parkedChanged(e.paneId, false);
    emit pendingChanged();
    e.completion(accepted);
}

void ApprovalDesk::setRemoteMode(bool on) {
    if (m_remoteMode == on) return;
    m_remoteMode = on;
    if (!on) m_remotePending.clear();
    emit pendingChanged();
}

void ApprovalDesk::setRemotePending(const QVariantList& entries) {
    m_remotePending = entries;
    emit pendingChanged();
}

void ApprovalDesk::setRemoteSessionAutoApprove(bool on) {
    if (on == m_sessionAutoApprove) return;
    m_sessionAutoApprove = on;
    emit sessionAutoApproveChanged();
}

bool ApprovalDesk::resolve(int id, bool accepted, const QString& remember) {
    const auto scope = approval::parseRemember(remember);
    if (!scope) return false;
    if (m_remoteMode) {
        return m_remoteResolver ? m_remoteResolver(id, accepted, remember) : false;
    }
    for (int i = 0; i < m_entries.size(); ++i) {
        if (m_entries[i].id != id) continue;
        const QString paneId = m_entries[i].paneId, path = m_entries[i].path;
        const bool alwaysAsk = m_entries[i].alwaysAsk;
        finish(i, accepted);
        if (!accepted || *scope == approval::Remember::None || alwaysAsk || paneId.isEmpty()) return true;
        m_session[paneId].record(*scope, path);
        // A new allowance may cover other waiting requests from the pane.
        for (int k = m_entries.size() - 1; k >= 0; --k)
            if (m_entries[k].paneId == paneId && !m_entries[k].alwaysAsk &&
                decideFor(paneId, m_entries[k].path, m_entries[k].callerPane).decision == approval::Decision::Allow)
                finish(k, true);
        return true;
    }
    return false;
}

void ApprovalDesk::resolveFirst(bool accepted) {
    if (m_remoteMode) {
        if (!m_remotePending.isEmpty()) resolve(m_remotePending.first().toMap().value("id").toInt(), accepted);
        return;
    }
    if (!m_entries.isEmpty()) resolve(m_entries.first().id, accepted);
}

void ApprovalDesk::withdraw(int id) {
    for (int i = 0; i < m_entries.size(); ++i) {
        if (m_entries[i].id != id) continue;
        const Entry e = m_entries.takeAt(i);
        emit decision(e.id, e.paneId, e.path, "withdrawn");
        if (!e.paneId.isEmpty() && countForPane(e.paneId) == 0) emit parkedChanged(e.paneId, false);
        emit pendingChanged();
        return;
    }
}

void ApprovalDesk::drainAll() {
    if (m_remoteMode) return;
    withdrawUndecided();
    while (!m_entries.isEmpty()) finish(0, !m_entries.first().alwaysAsk);
}

void ApprovalDesk::withdrawUndecided() {
    if (m_remoteMode) return;
    for (qsizetype i = 0; i < m_entries.size();) {
        if (!m_entries[i].unanswered) {
            ++i;
            continue;
        }
        const auto unanswered = m_entries[i].unanswered;
        withdraw(m_entries[i].id);
        unanswered();
    }
}

int ApprovalDesk::countForPane(const QString& paneId) const {
    int n = 0;
    if (m_remoteMode) {
        for (const QVariant& v : m_remotePending)
            if (v.toMap().value("paneId").toString() == paneId) ++n;
        return n;
    }
    for (const Entry& e : m_entries)
        if (e.paneId == paneId) ++n;
    return n;
}

QVariantList ApprovalDesk::pending() const {
    if (m_remoteMode) return m_remotePending;
    QVariantList out;
    const QString home = QDir::homePath();
    for (const Entry& e : m_entries) {
        const textdiff::Result d = textdiff::diff(e.oldText, e.newText, m_context);
        QVariantList lines;
        for (const textdiff::Line& l : d.lines) {
            const char* kind = l.kind == textdiff::Line::Added     ? "add"
                             : l.kind == textdiff::Line::Removed   ? "del"
                             : l.kind == textdiff::Line::Hunk      ? "hunk"
                                                                   : "ctx";
            lines << QVariantMap{{"kind", kind}, {"text", l.text}, {"oldLine", l.oldLine}, {"newLine", l.newLine}};
        }
        const QFileInfo info(e.path);
        const QString folder = info.absolutePath();
        out << QVariantMap{{"id", e.id},
                           {"paneId", e.paneId},
                           {"path", e.path},
                           {"name", info.fileName()},
                           {"directory", approval::isWithin(folder, home) ? "~" + folder.mid(home.size()) : folder},
                           {"isNew", e.oldText.isEmpty()},
                           {"added", d.added},
                           {"removed", d.removed},
                           {"lines", lines},
                           {"alwaysAsk", e.alwaysAsk},
                           {"reason", approval::reasonName(e.reason)},
                           {"project", e.project},
                           {"requestedAt", e.requestedAt.toMSecsSinceEpoch()}};
    }
    return out;
}
