#pragma once

#include "../imagepreview.h"
#include "editortext.h"
#include "recovery.h"
#include "../reviewcomments.h"

#include <QColor>
#include <QDateTime>
#include <QFileSystemWatcher>
#include <QObject>
#include <QPointer>
#include <QQuickTextDocument>
#include <QTimer>
#include <QUrl>
#include <QVariantMap>
#include <functional>
#include <optional>

class SyntaxHighlighter;
class QTextDocument;
class WorkspaceBackend;

// One file open in the built-in editor, as the Mac's EditorViewController
// holds it: reading and writing with the file's own encoding, the check
// that a save won't silently revert an edit made behind our back (an agent
// rewriting the open file is routine here), live reload (a clean buffer
// follows the file; a dirty one is offered Reload / Keep Mine), syntax
// colors, line editing, Format Document, Send Selection to Agent, and
// Markdown read mode. The text lives in the QML TextEdit's document.
class EditorDocument : public QObject {
    Q_OBJECT
    Q_PROPERTY(QQuickTextDocument* textDocument READ textDocument WRITE setTextDocument NOTIFY textDocumentChanged)
    Q_PROPERTY(QString path READ path NOTIFY pathChanged)
    Q_PROPERTY(QString fileName READ fileName NOTIFY pathChanged)
    Q_PROPERTY(QString directory READ directory NOTIFY pathChanged)
    Q_PROPERTY(QString extension READ extension NOTIFY pathChanged)
    Q_PROPERTY(bool isMarkdown READ isMarkdown NOTIFY pathChanged)
    Q_PROPERTY(bool canFormat READ canFormat NOTIFY pathChanged)
    Q_PROPERTY(bool modified READ modified NOTIFY modifiedChanged)
    Q_PROPERTY(bool opening READ opening NOTIFY busyChanged)
    Q_PROPERTY(bool saving READ saving NOTIFY busyChanged)
    Q_PROPERTY(bool formatting READ formatting NOTIFY formattingChanged)
    Q_PROPERTY(bool externalChange READ externalChange NOTIFY externalChangeChanged)
    // Edits to this file that an earlier editor never saved (Cortland crashed
    // or was killed), for the person to recover or discard. Local files that
    // can be written only.
    Q_PROPERTY(bool recoveryAvailable READ recoveryAvailable NOTIFY recoveryChanged)
    Q_PROPERTY(QDateTime recoverySavedAt READ recoverySavedAt NOTIFY recoveryChanged)
    Q_PROPERTY(bool liveReload READ liveReload WRITE setLiveReload NOTIFY liveReloadChanged)
    Q_PROPERTY(QString searchTerm READ searchTerm WRITE setSearchTerm NOTIFY searchTermChanged)
    // Find, replace and the highlighting of searchTerm match case.
    Q_PROPERTY(bool searchCaseSensitive READ searchCaseSensitive WRITE setSearchCaseSensitive NOTIFY
                   searchCaseSensitiveChanged)
    Q_PROPERTY(QString encodingName READ encodingName NOTIFY pathChanged)
    Q_PROPERTY(QString loadError READ loadError NOTIFY loadErrorChanged)
    Q_PROPERTY(bool readOnly READ readOnly NOTIFY readOnlyChanged)
    Q_PROPERTY(QString readOnlyReason READ readOnlyReason NOTIFY readOnlyChanged)
    Q_PROPERTY(int lineCount READ lineCount NOTIFY lineCountChanged)
    // An image file is shown as its picture instead of text (local files).
    Q_PROPERTY(bool isImage READ isImage NOTIFY pathChanged)
    Q_PROPERTY(QUrl imageUrl READ imageUrl NOTIFY pathChanged)
    Q_PROPERTY(int imageWidth READ imageWidth NOTIFY pathChanged)
    Q_PROPERTY(int imageHeight READ imageHeight NOTIFY pathChanged)
    Q_PROPERTY(QString imageCaption READ imageCaption NOTIFY pathChanged)

public:
    // What the window provides: delivering a prompt to an agent pane, the
    // panes that may take one, and the clipboard. Set once in main.cpp.
    struct Environment {
        std::function<bool(const QString& paneId, const QString& text)> sendToAgent;
        std::function<QList<reviewcomments::AgentPane>()> agentPanes;
        std::function<void(const QString&)> copyToClipboard;
    };
    static void setEnvironment(Environment env);

    explicit EditorDocument(QObject* parent = nullptr);
    ~EditorDocument() override;

    QQuickTextDocument* textDocument() const { return m_quickDocument; }
    void setTextDocument(QQuickTextDocument* document);
    QString path() const { return m_path; }
    QString fileName() const;
    QString directory() const;
    QString extension() const;
    bool isMarkdown() const;
    bool canFormat() const;
    bool modified() const;
    bool opening() const { return m_opening; }
    bool saving() const { return m_saving; }
    bool formatting() const { return m_formatting; }
    bool externalChange() const { return m_externalChange; }
    bool recoveryAvailable() const { return m_offered.has_value(); }
    QDateTime recoverySavedAt() const { return m_offered ? m_offered->savedAt : QDateTime(); }
    bool liveReload() const { return m_liveReload; }
    void setLiveReload(bool on);
    QString searchTerm() const;
    void setSearchTerm(const QString& term);
    bool searchCaseSensitive() const;
    void setSearchCaseSensitive(bool on);
    QString encodingName() const { return editorfile::encodingName(m_contents.encoding); }
    QString loadError() const { return m_loadError; }
    bool readOnly() const { return m_readOnly; }
    QString readOnlyReason() const { return m_readOnlyReason; }
    int lineCount() const;
    bool isImage() const { return m_image.has_value(); }
    QUrl imageUrl() const;
    int imageWidth() const { return m_image ? m_image->width : 0; }
    int imageHeight() const { return m_image ? m_image->height : 0; }
    QString imageCaption() const;

    static QString computeReadOnlyReason(bool writable, bool ownedByCurrentUser, const QString& owner);

    // Opens `path`; false (with loadError set) for a missing, binary, or
    // too-large file. An image Qt can decode (not SVG, which stays text to
    // edit) opens as a picture instead, at any size.
    Q_INVOKABLE bool open(const QString& path);
    // Saves. Returns "" when saved; "external" when the file changed on disk
    // since it was read (call again with overwrite); "encoding" when the
    // buffer holds characters the file's encoding can't (call again with
    // toUtf8); otherwise "error:" and the reason.
    Q_INVOKABLE QString save(bool overwrite = false, bool toUtf8 = false);
    // Replaces the buffer with the file as it is now; unsaved edits go.
    Q_INVOKABLE bool reload();
    // Keep Mine: the bar goes until the file changes again.
    Q_INVOKABLE void keepMine();
    // Puts the edits found (recoveryAvailable) in the buffer, unsaved, as one
    // undo step. When the file has changed since they were made, that counts as
    // an external change: saving asks first.
    Q_INVOKABLE bool recover();
    // Deletes the edits found; the buffer stays as it is.
    Q_INVOKABLE void discardRecovery();
    // The person is closing the editor without saving: its unsaved edits
    // aren't kept for recovery, unless more are made.
    Q_INVOKABLE void discardUnsaved();
    Q_INVOKABLE QString text() const;

    // Line editing on the selection [start, end); each returns the new
    // selection {start, end}, or an empty map when nothing changed. Each is
    // one undo step.
    Q_INVOKABLE QVariantMap toggleComment(int start, int end);
    Q_INVOKABLE QVariantMap reindent(int start, int end, bool add);
    Q_INVOKABLE QVariantMap tab(int start, int end, bool shift);
    Q_INVOKABLE QVariantMap newline(int start, int end);

    // The character offset of 1-based `line` and `column` (column clamped
    // to the line), or -1 when the line doesn't exist.
    Q_INVOKABLE int positionOf(int line, int column = 1) const;
    // The 1-based line and column of an offset: {line, column}.
    Q_INVOKABLE QVariantMap lineColumn(int position) const;
    // The next (or previous) occurrence of `term` from `from`, wrapping, any case
    // unless searchCaseSensitive: {start, end}, or an empty map.
    Q_INVOKABLE QVariantMap find(const QString& term, int from, bool backward) const;
    // How many times `term` is in the text: not overlapping, counted from the
    // start. find() and the two below go by the same matches.
    Q_INVOKABLE int countOf(const QString& term) const;
    // Replaces the selection [start, end) when it is a match of `term`, and
    // returns the match after it (wrapping) to select, or an empty map. When
    // it isn't one, nothing changes. `with` goes in as it is.
    Q_INVOKABLE QVariantMap replaceMatch(const QString& term, const QString& with, int start, int end);
    // Replaces every match as one undo step; returns how many.
    Q_INVOKABLE int replaceAllMatches(const QString& term, const QString& with);

    // Format Document: runs the project's formatter off the main thread and
    // applies the result as one undoable edit (not saved). formatFinished
    // reports the caret to restore, or a failure.
    Q_INVOKABLE void format(int caret);

    // Send Selection to Agent. prepareSelection reads the selected lines and
    // the reference: {reference, lines, dirty, root}. sendMode is the
    // primary button: {kind: copy|send|choose, label, agents: [{id, label}]}.
    // deliverSelection sends to `agentId` (copies when empty); false when it
    // couldn't.
    Q_INVOKABLE QVariantMap prepareSelection(int start, int end) const;
    Q_INVOKABLE QVariantMap sendMode(const QString& root) const;
    Q_INVOKABLE bool deliverSelection(const QString& agentId, const QString& instruction, const QVariantMap& prepared);

    // Markdown read mode: renders the buffer into `target` (a read-only
    // TextEdit's document). `style`: {fontFamily, codeFamily, fontSize,
    // text, secondary, muted, link, codeBackground}.
    Q_INVOKABLE void renderReader(QQuickTextDocument* target, const QVariantMap& style) const;
    // The fills behind the reader's code blocks: [{y, height}].
    Q_INVOKABLE QVariantList readerFills(QQuickTextDocument* target) const;
    // The local file a reader link points at, or "".
    Q_INVOKABLE QString linkTarget(const QString& link) const;

    // Syntax colors: {text, comment, keyword, string, number, function, type, search}.
    Q_INVOKABLE void setColors(const QVariantMap& colors);

    // How long after an edit the unsaved text is written for recovery.
    void setRecoveryDelay(int ms) { m_recoveryTimer.setInterval(ms); }
    // Test hook.
    SyntaxHighlighter* highlighter() const { return m_highlighter; }
    void setBackend(WorkspaceBackend* backend);
    WorkspaceBackend* backend() const;

signals:
    void textDocumentChanged();
    void pathChanged();
    void modifiedChanged();
    void busyChanged();
    void openFinished(bool ok);
    void saveFinished(const QString& result);
    void formattingChanged();
    void externalChangeChanged();
    void recoveryChanged();
    void liveReloadChanged();
    void searchTermChanged();
    void searchCaseSensitiveChanged();
    void loadErrorChanged();
    void readOnlyChanged();
    void lineCountChanged();
    // Around a reload from disk (live or Reload), so the view can keep its
    // place, or stay at the bottom when it was there.
    void aboutToReload();
    void reloaded();
    // Format Document is done: `error` empty and `caret` where the caret
    // goes, or a title and message to show.
    void formatFinished(const QString& errorTitle, const QString& error, int caret);
    // Prettier ran with only its defaults; said once per launch.
    void notice(const QString& title, const QString& text);

private:
    QTextDocument* document() const;
    void setLoadError(const QString& e);
    void setReadOnlyState(bool readOnly, const QString& reason);
    void applyEdit(const lineops::Edit& edit);
    QVariantMap applyLineEdit(const std::optional<lineops::Edit>& edit);
    void watch();
    void checkExternal();
    void setExternalChange(bool on);
    void replaceAll(const QString& text);
    bool openImage(const QString& path);
    void saveRecovery();
    void removeRecovery();
    void releaseRecovery();
    void findRecovery();
    void setOffered(std::optional<editorrecovery::Snapshot> offered);
    editorrecovery::Snapshot currentSnapshot();

    QPointer<QQuickTextDocument> m_quickDocument;
    SyntaxHighlighter* m_highlighter = nullptr;
    QString m_path;
    std::optional<imagepreview::Info> m_image;
    int m_imageRevision = 0;  // in imageUrl, so a rewritten file is read again
    editorfile::Contents m_contents;
    editorfile::Stamp m_stamp;
    editorfile::Stamp m_dismissed;
    editorfile::Stamp m_lastExternalStamp;
    QString m_sha256;
    QString m_dismissedSha256;
    QString m_lastExternalSha256;
    bool m_externalChange = false;
    bool m_liveReload = true;
    bool m_opening = false;
    bool m_saving = false;
    bool m_formatting = false;
    bool m_checkExternalInFlight = false;
    quint64 m_openGen = 0;
    quint64 m_saveGen = 0;
    QString m_loadError;
    bool m_readOnly = false;
    QString m_readOnlyReason;
    QString m_pendingPath;
    QFileSystemWatcher m_watcher;
    QTimer m_watchDebounce;
    QTimer m_recoveryTimer;
    QString m_recoveryPath;      // the open file's canonical path; empty when its edits aren't kept
    QString m_recoveryFile;      // this editor's own snapshot, once it has written one
    int m_recoveryRevision = -1; // of the document, when that was written (or discarded)
    std::optional<editorrecovery::Snapshot> m_offered;
    WorkspaceBackend* m_backend = nullptr;
    quint64 m_remoteWatchId = 0;
};
