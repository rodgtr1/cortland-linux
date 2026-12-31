#include "editordocument.h"

#include "formatter.h"
#include "markdownreader.h"
#include "syntaxhighlighter.h"
#include "../gitservice.h"
#include "../workspacebackend.h"

#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QStringMatcher>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QtConcurrent>

#include <algorithm>
#include <unistd.h>

namespace {
EditorDocument::Environment g_env;
bool g_suggestedPrettierConfig = false;
}

void EditorDocument::setEnvironment(Environment env) { g_env = std::move(env); }

EditorDocument::EditorDocument(QObject* parent) : QObject(parent), m_highlighter(new SyntaxHighlighter(this)) {
    m_watchDebounce.setSingleShot(true);
    m_watchDebounce.setInterval(150);
    connect(&m_watchDebounce, &QTimer::timeout, this, &EditorDocument::checkExternal);
    const auto changed = [this](const QString&) {
        // An atomic replace drops the file from the watch; take it back.
        if (!m_path.isEmpty() && !m_watcher.files().contains(editorfile::writeTarget(m_path)) &&
            QFileInfo::exists(m_path))
            m_watcher.addPath(editorfile::writeTarget(m_path));
        m_watchDebounce.start();
    };
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, changed);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, changed);
    m_recoveryTimer.setSingleShot(true);
    m_recoveryTimer.setInterval(2000);
    connect(&m_recoveryTimer, &QTimer::timeout, this, &EditorDocument::saveRecovery);
    // Quitting without a question, as on SIGTERM, keeps the last edits too.
    connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, [this] {
        saveRecovery();
        editorrecovery::flush();
    });
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote()) {
        connect(b, &WorkspaceBackend::reconnected, this, [this] {
            if (!m_path.isEmpty() && m_liveReload) checkExternal();
        });
    }
}

EditorDocument::~EditorDocument() {
    releaseRecovery();
    if (m_remoteWatchId != 0) {
        backend()->removeWatch(m_remoteWatchId);
        m_remoteWatchId = 0;
    }
}

void EditorDocument::setBackend(WorkspaceBackend* b) {
    if (m_remoteWatchId != 0) {
        backend()->removeWatch(m_remoteWatchId);
        m_remoteWatchId = 0;
    }
    m_backend = b;
    if (m_backend && m_backend->isRemote()) {
        connect(m_backend, &WorkspaceBackend::reconnected, this, [this] {
            if (!m_path.isEmpty() && m_liveReload) checkExternal();
        });
    }
}

WorkspaceBackend* EditorDocument::backend() const {
    return m_backend ? m_backend : WorkspaceBackend::current();
}

QTextDocument* EditorDocument::document() const {
    return m_quickDocument ? m_quickDocument->textDocument() : nullptr;
}

void EditorDocument::setTextDocument(QQuickTextDocument* quick) {
    if (m_quickDocument == quick) return;
    if (QTextDocument* old = document()) disconnect(old, nullptr, this, nullptr);
    m_quickDocument = quick;
    QTextDocument* doc = document();
    m_highlighter->attach(doc);
    if (doc) {
        connect(doc, &QTextDocument::modificationChanged, this, &EditorDocument::modifiedChanged);
        connect(doc, &QTextDocument::blockCountChanged, this, &EditorDocument::lineCountChanged);
        // Not restarted by each edit, so steady typing is written as it goes.
        connect(doc, &QTextDocument::contentsChanged, this, [this] {
            if (!m_recoveryPath.isEmpty() && !m_recoveryTimer.isActive()) m_recoveryTimer.start();
        });
        // Saved, reloaded, or undone back to the file.
        connect(doc, &QTextDocument::modificationChanged, this, [this](bool modified) {
            if (!modified) removeRecovery();
        });
    }
    emit textDocumentChanged();
    if (doc && !m_pendingPath.isEmpty()) open(std::exchange(m_pendingPath, {}));
}

QString EditorDocument::fileName() const { return m_path.isEmpty() ? tr("Untitled") : QFileInfo(m_path).fileName(); }
QString EditorDocument::directory() const { return m_path.isEmpty() ? QString() : QFileInfo(m_path).absolutePath(); }
QString EditorDocument::extension() const { return QFileInfo(m_path).suffix().toLower(); }
bool EditorDocument::isMarkdown() const { return markdownreader::isMarkdown(extension()); }
bool EditorDocument::canFormat() const {
    return !m_path.isEmpty() && !m_readOnly && !backend()->isRemote() && !formatter::tools(extension()).isEmpty();
}
bool EditorDocument::modified() const { return document() && document()->isModified(); }
int EditorDocument::lineCount() const { return document() ? document()->blockCount() : 0; }
QString EditorDocument::searchTerm() const { return m_highlighter->searchTerm(); }

void EditorDocument::setSearchTerm(const QString& term) {
    if (term.trimmed() == m_highlighter->searchTerm()) return;
    m_highlighter->setSearchTerm(term);
    emit searchTermChanged();
}

bool EditorDocument::searchCaseSensitive() const { return m_highlighter->searchCaseSensitive(); }

void EditorDocument::setSearchCaseSensitive(bool on) {
    if (on == searchCaseSensitive()) return;
    m_highlighter->setSearchCaseSensitive(on);
    emit searchCaseSensitiveChanged();
}

void EditorDocument::setLiveReload(bool on) {
    if (on == m_liveReload) return;
    m_liveReload = on;
    watch();
    if (!on) setExternalChange(false);
    emit liveReloadChanged();
}

void EditorDocument::setLoadError(const QString& e) {
    if (e == m_loadError) return;
    m_loadError = e;
    emit loadErrorChanged();
}

QString EditorDocument::computeReadOnlyReason(bool writable, bool ownedByCurrentUser, const QString& owner) {
    if (writable) return {};
    if (!ownedByCurrentUser && !owner.isEmpty()) return tr("Owned by %1").arg(owner);
    return tr("No write permission");
}

void EditorDocument::setReadOnlyState(bool readOnly, const QString& reason) {
    if (m_readOnly == readOnly && m_readOnlyReason == reason) return;
    m_readOnly = readOnly;
    m_readOnlyReason = reason;
    emit readOnlyChanged();
    emit pathChanged();  // canFormat depends on readOnly
}

QString EditorDocument::text() const { return document() ? SyntaxHighlighter::plainText(document()) : QString(); }

bool EditorDocument::open(const QString& path) {
    QTextDocument* doc = document();
    if (!doc) {
        m_pendingPath = path;
        return true;
    }
    m_image.reset();
    WorkspaceBackend* b = backend();
    if (b->isRemote()) {
        const QString cleanPath = QDir::cleanPath(path);
        const QString root = QFileInfo(cleanPath).absolutePath();
        const quint64 gen = ++m_openGen;
        releaseRecovery();
        m_path = cleanPath;
        m_opening = true;
        setLoadError({});
        setReadOnlyState(false, {});
        setExternalChange(false);
        emit pathChanged();
        emit busyChanged();

        auto* watcher = new QFutureWatcher<workspace::ReadFileResult>(this);
        connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, gen, cleanPath] {
            const workspace::ReadFileResult res = watcher->result();
            watcher->deleteLater();
            if (gen != m_openGen) return;
            m_opening = false;
            emit busyChanged();
            QTextDocument* d = document();
            if (!d) {
                emit openFinished(false);
                return;
            }
            if (!res.ok) {
                if (res.code == QLatin1String("too_large")) {
                    setLoadError(tr("%1 is too large to open here (over %2 MB).")
                                     .arg(QFileInfo(cleanPath).fileName())
                                     .arg(editorfile::kMaxFileSize >> 20));
                } else if (res.code == QLatin1String("not_found") || res.code == QLatin1String("not_file")) {
                    setLoadError(tr("%1 doesn't exist or isn't a file.").arg(cleanPath));
                } else {
                    setLoadError(res.error.isEmpty() ? tr("Couldn't open %1.").arg(QFileInfo(cleanPath).fileName())
                                                     : res.error);
                }
                emit openFinished(false);
                return;
            }
            if (res.binary) {
                setLoadError(tr("%1 is a binary file.").arg(QFileInfo(cleanPath).fileName()));
                emit openFinished(false);
                return;
            }
            setLoadError({});
            setReadOnlyState(!res.writable,
                             computeReadOnlyReason(res.writable, res.ownedByCurrentUser, res.owner));
            m_contents = editorfile::decode(res.bytes);
            m_stamp = {QDateTime::fromMSecsSinceEpoch(res.mtimeMs), res.size};
            m_sha256 = res.sha256;
            m_dismissed = {};
            m_dismissedSha256.clear();
            m_lastExternalStamp = m_stamp;
            m_lastExternalSha256 = m_sha256;
            setExternalChange(false);
            m_highlighter->setExtension(extension());
            d->setPlainText(m_contents.text);
            d->clearUndoRedoStacks();
            d->setModified(false);
            emit pathChanged();
            emit modifiedChanged();
            watch();
            emit openFinished(true);
        });
        watcher->setFuture(QtConcurrent::run([b, root, cleanPath]() {
            return b->readFile(root, cleanPath, editorfile::kMaxFileSize, false);
        }));
        return true;
    }
    if (openImage(path)) return true;
    const QFileInfo info(path);
    if (!info.isFile()) {
        setLoadError(tr("%1 doesn't exist or isn't a file.").arg(path));
        return false;
    }
    if (info.size() > editorfile::kMaxFileSize) {
        setLoadError(tr("%1 is too large to open here (over %2 MB).").arg(info.fileName()).arg(editorfile::kMaxFileSize >> 20));
        return false;
    }
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        setLoadError(tr("Couldn't open %1: %2").arg(info.fileName(), f.errorString()));
        return false;
    }
    const QByteArray bytes = f.readAll();
    if (editorfile::looksBinary(bytes)) {
        setLoadError(tr("%1 is a binary file.").arg(info.fileName()));
        return false;
    }
    releaseRecovery();
    setLoadError({});
    const bool writable = info.isWritable();
    const uint uid = info.ownerId();
    const bool ownedByCurrentUser = (uid == uint(-2)) || (uid == uint(::geteuid()));
    setReadOnlyState(!writable, computeReadOnlyReason(writable, ownedByCurrentUser, info.owner()));
    m_contents = editorfile::decode(bytes);
    m_path = info.absoluteFilePath();
    m_stamp = editorfile::stamp(m_path);
    m_sha256.clear();
    m_dismissed = {};
    m_dismissedSha256.clear();
    setExternalChange(false);
    m_highlighter->setExtension(extension());
    doc->setPlainText(m_contents.text);
    doc->clearUndoRedoStacks();
    doc->setModified(false);
    m_recoveryPath = info.canonicalFilePath();
    emit pathChanged();
    emit modifiedChanged();
    watch();
    findRecovery();
    return true;
}

QString EditorDocument::save(bool overwrite, bool toUtf8) {
    QTextDocument* doc = document();
    if (!doc || m_path.isEmpty() || m_image) return QStringLiteral("error:") + tr("Nothing to save.");
    if (m_readOnly) {
        const QString err = QStringLiteral("error:") + (m_readOnlyReason.isEmpty() ? tr("File is read-only.") : m_readOnlyReason);
        if (backend()->isRemote()) emit saveFinished(err);
        return err;
    }
    WorkspaceBackend* b = backend();
    if (b->isRemote()) {
        if (!b->isConnected()) {
            const QString err = QStringLiteral("error:") + b->disconnectedMessage(QStringLiteral("save"));
            emit saveFinished(err);
            return err;
        }
        const QString t = text();
        editorfile::Encoding encoding = m_contents.encoding;
        if (!editorfile::canEncode(t, encoding)) {
            if (!toUtf8) return QStringLiteral("encoding");
            encoding = editorfile::Encoding::Utf8;
        }
        if (m_saving) return QStringLiteral("pending");
        m_saving = true;
        emit busyChanged();

        workspace::WriteConflictCheck check;
        if (m_stamp.valid()) {
            check.hasMtime = true;
            check.expectedMtimeMs = m_stamp.modified.toMSecsSinceEpoch();
            check.hasSize = true;
            check.expectedSize = m_stamp.size;
        }
        check.expectedSha256 = m_sha256;
        const QString savePath = m_path;
        const QString root = QFileInfo(savePath).absolutePath();
        const QByteArray encoded = editorfile::encode(t, encoding, m_contents.crlf);
        const quint64 openGen = m_openGen;
        const quint64 saveGen = ++m_saveGen;

        auto* watcher = new QFutureWatcher<workspace::WriteFileResult>(this);
        connect(watcher, &QFutureWatcherBase::finished, this,
                [this, watcher, openGen, saveGen, encoding, savedText = t] {
                    const workspace::WriteFileResult res = watcher->result();
                    watcher->deleteLater();
                    if (saveGen != m_saveGen) return;
                    m_saving = false;
                    emit busyChanged();
                    if (openGen != m_openGen) return;
                    if (!res.ok) {
                        const QString out = res.code == QLatin1String("conflict")
                                                ? QStringLiteral("external")
                                                : (QStringLiteral("error:") + res.error);
                        emit saveFinished(out);
                        return;
                    }
                    if (encoding != m_contents.encoding) {
                        m_contents.encoding = encoding;
                        emit pathChanged();
                    }
                    m_stamp = {QDateTime::fromMSecsSinceEpoch(res.mtimeMs), res.size};
                    m_sha256 = res.sha256;
                    m_lastExternalStamp = m_stamp;
                    m_lastExternalSha256 = m_sha256;
                    m_dismissed = {};
                    m_dismissedSha256.clear();
                    setExternalChange(false);
                    // Preserve modified state if the user kept typing while the save was in flight.
                    if (QTextDocument* d = document(); d && text() == savedText) {
                        d->setModified(false);
                    }
                    emit saveFinished({});
                });
        watcher->setFuture(QtConcurrent::run([b, root, savePath, encoded, check, overwrite]() {
            return b->writeFile(root, savePath, encoded, check, overwrite);
        }));
        return QStringLiteral("pending");
    }
    if (!overwrite && editorfile::changedSince(m_stamp, editorfile::stamp(m_path))) return QStringLiteral("external");
    const QString t = text();
    editorfile::Encoding encoding = m_contents.encoding;
    if (!editorfile::canEncode(t, encoding)) {
        if (!toUtf8) return QStringLiteral("encoding");
        encoding = editorfile::Encoding::Utf8;
    }
    const QString error = editorfile::write(m_path, editorfile::encode(t, encoding, m_contents.crlf));
    if (!error.isEmpty()) return QStringLiteral("error:") + error;
    if (encoding != m_contents.encoding) {
        m_contents.encoding = encoding;
        emit pathChanged();
    }
    m_stamp = editorfile::stamp(m_path);
    m_dismissed = {};
    setExternalChange(false);
    doc->setModified(false);
    return {};
}

// Swaps in `newText` as one minimal edit, so the caret and the view stay
// where they were and the parse is updated incrementally.
void EditorDocument::replaceAll(const QString& newText) {
    QTextDocument* doc = document();
    const formatter::MinimalEdit e = formatter::minimalEdit(text(), newText);
    if (e.length == 0 && e.replacement.isEmpty()) return;
    QTextCursor c(doc);
    c.beginEditBlock();
    c.setPosition(e.start);
    c.setPosition(e.start + e.length, QTextCursor::KeepAnchor);
    c.insertText(e.replacement);
    c.endEditBlock();
}

// The picture at `path`, shown in place of the text; false when it isn't an
// image Qt can decode. SVG is text, so it opens in the editor as before.
bool EditorDocument::openImage(const QString& path) {
    QTextDocument* doc = document();
    const QFileInfo info(path);
    if (!doc || info.suffix().compare(QLatin1String("svg"), Qt::CaseInsensitive) == 0) return false;
    const std::optional<imagepreview::Info> image = imagepreview::read(path);
    if (!image) return false;
    ++m_openGen;  // a remote read still in flight no longer applies
    releaseRecovery();
    m_image = image;
    ++m_imageRevision;
    m_path = info.absoluteFilePath();
    m_contents = {};
    m_stamp = editorfile::stamp(m_path);
    m_sha256.clear();
    m_dismissed = {};
    m_dismissedSha256.clear();
    setLoadError({});
    setReadOnlyState(false, {});
    setExternalChange(false);
    m_highlighter->setExtension(extension());
    doc->setPlainText(QString());
    doc->clearUndoRedoStacks();
    doc->setModified(false);
    emit pathChanged();
    emit modifiedChanged();
    watch();
    return true;
}

QUrl EditorDocument::imageUrl() const {
    if (!m_image) return {};
    QUrl url = QUrl::fromLocalFile(m_path);
    url.setQuery(QStringLiteral("r=%1").arg(m_imageRevision));
    return url;
}

QString EditorDocument::imageCaption() const { return m_image ? imagepreview::caption(*m_image) : QString(); }

bool EditorDocument::reload() {
    QTextDocument* doc = document();
    if (!doc || m_path.isEmpty()) return false;
    if (m_image) return openImage(m_path);
    WorkspaceBackend* b = backend();
    if (b->isRemote()) {
        if (!b->isConnected()) return false;
        const QString reloadPath = m_path;
        const QString root = QFileInfo(reloadPath).absolutePath();
        const quint64 gen = m_openGen;
        auto* watcher = new QFutureWatcher<workspace::ReadFileResult>(this);
        connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, gen] {
            const workspace::ReadFileResult res = watcher->result();
            watcher->deleteLater();
            if (gen != m_openGen || !res.ok || res.binary) return;
            QTextDocument* d = document();
            if (!d) return;
            setReadOnlyState(!res.writable,
                             computeReadOnlyReason(res.writable, res.ownedByCurrentUser, res.owner));
            m_contents = editorfile::decode(res.bytes);
            m_stamp = {QDateTime::fromMSecsSinceEpoch(res.mtimeMs), res.size};
            m_sha256 = res.sha256;
            m_lastExternalStamp = m_stamp;
            m_lastExternalSha256 = m_sha256;
            m_dismissed = {};
            m_dismissedSha256.clear();
            emit aboutToReload();
            replaceAll(m_contents.text);
            d->clearUndoRedoStacks();
            d->setModified(false);
            setExternalChange(false);
            emit reloaded();
        });
        watcher->setFuture(QtConcurrent::run([b, root, reloadPath]() {
            return b->readFile(root, reloadPath, editorfile::kMaxFileSize, false);
        }));
        return true;
    }
    // The same limits as open(): an agent can grow (or replace) the file
    // while it's open, and reading it all would stall the window. The read is
    // capped too, for a file that grows between the stat and the read.
    const QFileInfo info(m_path);
    if (!info.isFile() || info.size() > editorfile::kMaxFileSize) return false;
    QFile f(m_path);
    if (!f.open(QIODevice::ReadOnly)) return false;
    const QByteArray bytes = f.read(editorfile::kMaxFileSize + 1);
    if (bytes.size() > editorfile::kMaxFileSize || editorfile::looksBinary(bytes)) return false;
    const bool writable = info.isWritable();
    const uint uid = info.ownerId();
    const bool ownedByCurrentUser = (uid == uint(-2)) || (uid == uint(::geteuid()));
    setReadOnlyState(!writable, computeReadOnlyReason(writable, ownedByCurrentUser, info.owner()));
    m_contents = editorfile::decode(bytes);
    m_stamp = editorfile::stamp(m_path);
    m_dismissed = {};
    emit aboutToReload();
    replaceAll(m_contents.text);
    doc->clearUndoRedoStacks();
    doc->setModified(false);
    setExternalChange(false);
    emit reloaded();
    findRecovery();
    return true;
}

// --- crash recovery ---------------------------------------------------------------------

editorrecovery::Snapshot EditorDocument::currentSnapshot() {
    if (m_recoveryFile.isEmpty()) m_recoveryFile = editorrecovery::claim(m_recoveryPath);
    m_recoveryRevision = document()->revision();
    return {m_recoveryFile, m_recoveryPath, m_stamp, QDateTime::currentDateTimeUtc(), text()};
}

// Writes the unsaved text, unless it's written already or was discarded.
void EditorDocument::saveRecovery() {
    m_recoveryTimer.stop();
    if (m_recoveryPath.isEmpty() || !modified() || document()->revision() == m_recoveryRevision) return;
    editorrecovery::write(currentSnapshot());
}

void EditorDocument::removeRecovery() {
    m_recoveryTimer.stop();
    m_recoveryRevision = -1;
    if (m_recoveryFile.isEmpty()) return;
    editorrecovery::remove(m_recoveryFile);
    editorrecovery::release(std::exchange(m_recoveryFile, {}));
}

// This editor is done with its file. Unsaved edits that nobody discarded stay
// on disk, for the next editor of it to offer.
void EditorDocument::releaseRecovery() {
    saveRecovery();
    if (!m_recoveryFile.isEmpty()) editorrecovery::release(std::exchange(m_recoveryFile, {}));
    m_recoveryPath.clear();
    m_recoveryRevision = -1;
    setOffered({});
}

void EditorDocument::setOffered(std::optional<editorrecovery::Snapshot> offered) {
    if (!offered && !m_offered) return;
    m_offered = std::move(offered);
    emit recoveryChanged();
}

// Offers the newest edits left for this file. Those the file has by now are of
// no use, and go.
void EditorDocument::findRecovery() {
    if (m_recoveryPath.isEmpty() || m_readOnly) return;
    const QString now = text();
    const bool clean = !modified();
    for (const editorrecovery::Snapshot& s : editorrecovery::orphans(m_recoveryPath)) {
        if (!clean || s.text != now) {
            setOffered(s);
            return;
        }
        editorrecovery::remove(s.file);
    }
    setOffered({});
}

bool EditorDocument::recover() {
    if (!m_offered || m_readOnly || !document()) return false;
    const editorrecovery::Snapshot found = *m_offered;
    setOffered({});
    emit aboutToReload();
    replaceAll(found.text);
    if (modified()) {
        const bool changed = editorfile::changedSince(found.base, m_stamp);
        if (changed) m_stamp = found.base;
        // The one found goes only once this editor's own has the same text.
        if (editorrecovery::writeNow(currentSnapshot())) editorrecovery::remove(found.file);
        if (changed && m_liveReload) setExternalChange(true);
    } else {
        editorrecovery::remove(found.file);  // saved since, by hand
    }
    emit reloaded();
    return true;
}

void EditorDocument::discardRecovery() {
    if (!m_offered) return;
    editorrecovery::remove(m_offered->file);
    setOffered({});
    findRecovery();  // an older one, from another window
}

void EditorDocument::discardUnsaved() {
    if (!modified()) return;
    removeRecovery();
    m_recoveryRevision = document()->revision();
}

void EditorDocument::keepMine() {
    WorkspaceBackend* b = backend();
    if (b->isRemote()) {
        m_dismissed = m_lastExternalStamp;
        m_dismissedSha256 = m_lastExternalSha256;
        setExternalChange(false);
        return;
    }
    m_dismissed = editorfile::stamp(m_path);
    setExternalChange(false);
}

void EditorDocument::setExternalChange(bool on) {
    if (on == m_externalChange) return;
    m_externalChange = on;
    emit externalChangeChanged();
}

void EditorDocument::watch() {
    WorkspaceBackend* b = backend();
    if (b->isRemote()) {
        if (m_remoteWatchId != 0) {
            b->removeWatch(m_remoteWatchId);
            m_remoteWatchId = 0;
        }
        if (!m_liveReload || m_path.isEmpty()) return;
        const QString root = QFileInfo(m_path).absolutePath();
        m_remoteWatchId = b->addWatch(workspace::WatchKind::File, root, {m_path, root},
                                      [this](const QStringList&) { m_watchDebounce.start(); });
        return;
    }
    if (!m_watcher.files().isEmpty()) m_watcher.removePaths(m_watcher.files());
    if (!m_watcher.directories().isEmpty()) m_watcher.removePaths(m_watcher.directories());
    if (!m_liveReload || m_path.isEmpty()) return;
    const QString target = editorfile::writeTarget(m_path);
    m_watcher.addPath(QFileInfo(target).absolutePath());
    if (QFileInfo::exists(target)) m_watcher.addPath(target);
}

// Something in the file's folder changed. Only this file's stamp decides,
// so an agent writing its neighbours costs a stat per burst.
void EditorDocument::checkExternal() {
    if (m_path.isEmpty() || !m_liveReload) return;
    WorkspaceBackend* b = backend();
    if (b->isRemote()) {
        if (!b->isConnected() || m_checkExternalInFlight) return;
        m_checkExternalInFlight = true;
        const QString checkPath = m_path;
        const QString root = QFileInfo(checkPath).absolutePath();
        const quint64 gen = m_openGen;
        auto* watcher = new QFutureWatcher<workspace::StatResult>(this);
        connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, gen] {
            const workspace::StatResult st = watcher->result();
            watcher->deleteLater();
            m_checkExternalInFlight = false;
            if (gen != m_openGen || !m_liveReload || !st.ok || !st.exists) return;
            setReadOnlyState(!st.writable,
                             computeReadOnlyReason(st.writable, st.ownedByCurrentUser, st.owner));
            const editorfile::Stamp current{QDateTime::fromMSecsSinceEpoch(st.mtimeMs), st.size};
            m_lastExternalStamp = current;
            m_lastExternalSha256 = st.sha256;
            const bool changed = editorfile::changedSince(m_stamp, current) ||
                                 (!m_sha256.isEmpty() && !st.sha256.isEmpty() && st.sha256 != m_sha256);
            if (!changed) return;
            if (modified()) {
                const bool sameDismissed = m_dismissed.valid() && !editorfile::changedSince(m_dismissed, current) &&
                                           (m_dismissedSha256.isEmpty() || st.sha256 == m_dismissedSha256);
                if (sameDismissed) return;
                setExternalChange(true);
            } else {
                reload();
            }
        });
        watcher->setFuture(QtConcurrent::run([b, root, checkPath]() { return b->stat(root, checkPath, true); }));
        return;
    }
    const QFileInfo localInfo(m_path);
    if (localInfo.exists()) {
        const bool writable = localInfo.isWritable();
        const uint uid = localInfo.ownerId();
        const bool ownedByCurrentUser = (uid == uint(-2)) || (uid == uint(::geteuid()));
        setReadOnlyState(!writable, computeReadOnlyReason(writable, ownedByCurrentUser, localInfo.owner()));
    }
    const editorfile::Stamp current = editorfile::stamp(m_path);
    if (!editorfile::changedSince(m_stamp, current)) return;
    if (modified()) {
        if (m_dismissed.valid() && !editorfile::changedSince(m_dismissed, current)) return;
        setExternalChange(true);
    } else {
        reload();
    }
}

// --- line editing ---------------------------------------------------------------------

void EditorDocument::applyEdit(const lineops::Edit& edit) {
    QTextCursor c(document());
    c.beginEditBlock();
    c.setPosition(edit.start);
    c.setPosition(edit.end, QTextCursor::KeepAnchor);
    c.insertText(edit.text);
    c.endEditBlock();
}

QVariantMap EditorDocument::applyLineEdit(const std::optional<lineops::Edit>& edit) {
    if (m_readOnly || !edit || !document()) return {};
    applyEdit(*edit);
    return {{"start", edit->selectionStart}, {"end", edit->selectionEnd}};
}

QVariantMap EditorDocument::toggleComment(int start, int end) {
    return applyLineEdit(lineops::toggleComment(text(), start, end, lineops::commentPrefix(extension())));
}
QVariantMap EditorDocument::reindent(int start, int end, bool add) {
    return applyLineEdit(lineops::reindent(text(), start, end, add));
}
QVariantMap EditorDocument::tab(int start, int end, bool shift) {
    return applyLineEdit(lineops::tab(text(), start, end, shift));
}
QVariantMap EditorDocument::newline(int start, int end) {
    return applyLineEdit(lineops::newline(text(), start, end));
}

int EditorDocument::positionOf(int line, int column) const {
    if (!document() || line < 1) return -1;
    const QTextBlock block = document()->findBlockByNumber(line - 1);
    if (!block.isValid()) return -1;
    return block.position() + std::clamp(column - 1, 0, block.length() - 1);
}

QVariantMap EditorDocument::lineColumn(int position) const {
    if (!document()) return {};
    const QTextBlock block = document()->findBlock(position);
    return {{"line", block.blockNumber() + 1}, {"column", position - block.position() + 1}};
}

// Where `term` starts in `text`: not overlapping, from the start.
static QList<int> matchesOf(const QString& term, const QString& text, bool caseSensitive) {
    QList<int> out;
    if (term.isEmpty()) return out;
    const QStringMatcher matcher(term, caseSensitive ? Qt::CaseSensitive : Qt::CaseInsensitive);
    for (qsizetype at = matcher.indexIn(text); at >= 0; at = matcher.indexIn(text, at + term.size())) out << int(at);
    return out;
}

QVariantMap EditorDocument::find(const QString& term, int from, bool backward) const {
    const QList<int> matches = matchesOf(term, text(), searchCaseSensitive());
    if (matches.isEmpty()) return {};
    const auto next = std::lower_bound(matches.cbegin(), matches.cend(), from);
    int at = 0;
    if (backward) at = next == matches.cbegin() ? matches.last() : *(next - 1);
    else at = next == matches.cend() ? matches.first() : *next;
    return {{"start", at}, {"end", at + int(term.size())}};
}

int EditorDocument::countOf(const QString& term) const { return int(matchesOf(term, text(), searchCaseSensitive()).size()); }

QVariantMap EditorDocument::replaceMatch(const QString& term, const QString& with, int start, int end) {
    if (m_readOnly || !document()) return {};
    if (end - start == term.size() && matchesOf(term, text(), searchCaseSensitive()).contains(start)) {
        applyEdit({start, end, with});
        start += int(with.size());
    }
    return find(term, start, false);
}

int EditorDocument::replaceAllMatches(const QString& term, const QString& with) {
    if (m_readOnly || !document()) return 0;
    const QString t = text();
    const QList<int> matches = matchesOf(term, t, searchCaseSensitive());
    if (matches.isEmpty()) return 0;
    const int size = int(term.size());
    // Each match is an edit of its own, so cursors between them stay put. But
    // Qt's time for a line grows with the square of the edits in it (a minute
    // for a minified file), so a line with very many is done in one.
    constexpr int kMaxEditsInLine = 1000;
    QTextCursor c(document());
    const auto replace = [&](int start, int end, const QString& text) {
        c.setPosition(start);
        c.setPosition(end, QTextCursor::KeepAnchor);
        c.insertText(text);
    };
    c.beginEditBlock();
    // Last first, so the places still to do don't move.
    for (qsizetype last = matches.size() - 1; last >= 0;) {
        const qsizetype lineStart = matches[last] > 0 ? t.lastIndexOf(u'\n', matches[last] - 1) + 1 : 0;
        const qsizetype first = std::lower_bound(matches.cbegin(), matches.cend(), lineStart) - matches.cbegin();
        if (last - first < kMaxEditsInLine) {
            for (qsizetype i = last; i >= first; --i) replace(matches[i], matches[i] + size, with);
        } else {
            QString line = with;
            for (qsizetype i = first + 1; i <= last; ++i) {
                const int from = matches[i - 1] + size;
                line += QStringView(t).mid(from, matches[i] - from);
                line += with;
            }
            replace(matches[first], matches[last] + size, line);
        }
        last = first - 1;
    }
    c.endEditBlock();
    return int(matches.size());
}

// --- Format Document ------------------------------------------------------------------

void EditorDocument::format(int caret) {
    if (m_formatting || !canFormat() || !document()) return;
    const QString original = text();
    const QString path = m_path;
    m_formatting = true;
    emit formattingChanged();
    struct Result {
        formatter::Outcome outcome;
        bool configMissing = false;
    };
    auto* watcher = new QFutureWatcher<Result>(this);
    connect(watcher, &QFutureWatcher<Result>::finished, this, [=, this] {
        const Result r = watcher->result();
        watcher->deleteLater();
        m_formatting = false;
        emit formattingChanged();
        switch (r.outcome.kind) {
        case formatter::Outcome::NoFormatter:
            emit formatFinished(tr("No formatter found"),
                                tr("No formatter found for .%1 files. Install %2 in the project or on your PATH.")
                                    .arg(QFileInfo(path).suffix(), r.outcome.tools.join(tr(" or "))),
                                caret);
            return;
        case formatter::Outcome::Failed:
            emit formatFinished(tr("Formatting failed"), r.outcome.text, caret);
            return;
        case formatter::Outcome::Formatted: break;
        }
        // The result describes the text that was sent; if the buffer moved
        // on meanwhile, applying it would discard those changes.
        if (m_path != path || text() != original || r.outcome.text == original) {
            emit formatFinished({}, {}, caret);
            return;
        }
        const formatter::MinimalEdit e = formatter::minimalEdit(original, r.outcome.text);
        QTextCursor c(document());
        c.beginEditBlock();
        c.setPosition(e.start);
        c.setPosition(e.start + e.length, QTextCursor::KeepAnchor);
        c.insertText(e.replacement);
        c.endEditBlock();
        emit formatFinished({}, {}, formatter::caretAfter(e, caret));
        if (r.configMissing && !g_suggestedPrettierConfig) {
            g_suggestedPrettierConfig = true;
            emit notice(tr("No Prettier config found"),
                        tr("%1 was formatted with Prettier's built-in defaults. To set your own style, add a "
                           ".prettierrc file to the project root, or to your home folder to cover every project "
                           "that has none.")
                            .arg(QFileInfo(path).fileName()));
        }
    });
    watcher->setFuture(QtConcurrent::run([original, path] {
        const QString searchPath = formatter::shellSearchPath();
        Result r{formatter::format(original, path, searchPath)};
        if (r.outcome.kind == formatter::Outcome::Formatted)
            r.configMissing = formatter::prettierConfigMissing(path, searchPath);
        return r;
    }));
}

// --- Send Selection to Agent ---------------------------------------------------------

QVariantMap EditorDocument::prepareSelection(int start, int end) const {
    if (m_path.isEmpty()) return {};
    const QString t = text();
    const auto range = selectionprompt::lineRange(t, start, end);
    const QString root = git::Service().repositoryRoot(directory());
    return {{"reference", selectionprompt::reference(m_path, root, range)},
            {"lines", selectionprompt::lines(t, range)},
            {"dirty", modified()},
            {"root", root}};
}

QVariantMap EditorDocument::sendMode(const QString& root) const {
    QList<reviewcomments::Agent> candidates;
    if (!root.isEmpty() && g_env.agentPanes) candidates = reviewcomments::candidates(g_env.agentPanes(), root);
    const auto mode = reviewcomments::SendMode::forAgents(candidates);
    QVariantList agents;
    for (const reviewcomments::Agent& a : mode.agents) agents << QVariantMap{{"id", a.id}, {"label", a.label}};
    QString label;
    switch (mode.kind) {
    case reviewcomments::SendMode::Copy: label = tr("Copy"); break;
    case reviewcomments::SendMode::Send: label = tr("Send to %1").arg(mode.agents.first().label); break;
    case reviewcomments::SendMode::Choose: label = tr("Send to Agent"); break;
    }
    static const char* kinds[] = {"copy", "send", "choose"};
    return {{"kind", QString::fromLatin1(kinds[mode.kind])}, {"label", label}, {"agents", agents}};
}

bool EditorDocument::deliverSelection(const QString& agentId, const QString& instruction, const QVariantMap& prepared) {
    if (instruction.trimmed().isEmpty()) return false;
    const QString message = selectionprompt::message(instruction, prepared.value("reference").toString(),
                                                     prepared.value("lines").toStringList(),
                                                     prepared.value("dirty").toBool());
    if (agentId.isEmpty()) {
        if (!g_env.copyToClipboard) return false;
        g_env.copyToClipboard(message);
        return true;
    }
    return g_env.sendToAgent && g_env.sendToAgent(agentId, message);
}

// --- Markdown read mode ---------------------------------------------------------------

void EditorDocument::renderReader(QQuickTextDocument* target, const QVariantMap& style) const {
    if (!target || !target->textDocument()) return;
    markdownreader::Style s;
    const qreal size = style.value("fontSize", 15).toReal();
    s.body = QFont(style.value("fontFamily").toString());
    s.body.setPointSizeF(size);
    s.code = QFont(style.value("codeFamily", "monospace").toString());
    s.code.setPointSizeF(size - 1);
    s.code.setStyleHint(QFont::Monospace);
    s.text = style.value("text").value<QColor>();
    s.secondary = style.value("secondary").value<QColor>();
    s.muted = style.value("muted").value<QColor>();
    s.link = style.value("link").value<QColor>();
    s.codeBackground = style.value("codeBackground").value<QColor>();
    markdownreader::render(target->textDocument(), text(), directory(), s);
}

QVariantList EditorDocument::readerFills(QQuickTextDocument* target) const {
    QVariantList out;
    if (!target || !target->textDocument()) return out;
    for (const QRectF& r : markdownreader::fills(target->textDocument()))
        out << QVariantMap{{"y", r.y()}, {"height", r.height()}};
    return out;
}

QString EditorDocument::linkTarget(const QString& link) const {
    return markdownreader::localTarget(link, directory());
}

void EditorDocument::setColors(const QVariantMap& c) {
    SyntaxHighlighter::Colors colors;
    colors.text = c.value("text").value<QColor>();
    colors.comment = c.value("comment").value<QColor>();
    colors.keyword = c.value("keyword").value<QColor>();
    colors.string = c.value("string").value<QColor>();
    colors.number = c.value("number").value<QColor>();
    colors.function = c.value("function").value<QColor>();
    colors.type = c.value("type").value<QColor>();
    colors.search = c.value("search").value<QColor>();
    m_highlighter->setColors(colors);
}
