#include "agentmail.h"

#include <QFile>
#include <QRegularExpression>
#include <QStringList>

namespace agentmail {

QString label(const QString& name, const QString& paneId) {
    return name.isEmpty() ? QStringLiteral("pane ") + paneId.left(8) : name;
}

QString clean(const QString& text) {
    QString out;
    out.reserve(text.size());
    for (const QChar c : text) {
        if (c == QLatin1Char('\n') || c == QLatin1Char('\t')) {
            out += c;
            continue;
        }
        if (c == QLatin1Char('\r')) {
            out += QLatin1Char('\n');
            continue;
        }
        const auto cat = c.category();
        if (cat == QChar::Other_Control || cat == QChar::Other_Format) continue;
        out += c;
    }
    // A sender can't open or close an envelope of its own: "<cortland" and
    // "</cortland" lose their angle bracket to a look-alike.
    static const QRegularExpression tag(QStringLiteral("<(/?)(cortland)"), QRegularExpression::CaseInsensitiveOption);
    out.replace(tag, QStringLiteral("‹\\1\\2"));
    constexpr int kMax = 16000;
    if (out.size() > kMax) out = out.left(kMax) + QStringLiteral("\n[… cut at 16000 characters]");
    return out.trimmed();
}

QString wrap(const QString& from, const QString& text) { return wrap(from, text, {}); }

QString wrap(const QString& from, const QString& text, const QList<QPair<QString, QString>>& attributes) {
    auto attr = [](const QString& v) {
        QString s = clean(v);
        s.replace(QLatin1Char('"'), QLatin1Char('\''));
        s.replace(QLatin1Char('\n'), QLatin1Char(' '));
        return s;
    };
    QString open = QStringLiteral("<cortland");
    if (!from.isEmpty()) open += QStringLiteral(" from=\"%1\"").arg(attr(from));
    for (const auto& [key, value] : attributes)
        if (!value.isEmpty()) open += QStringLiteral(" %1=\"%2\"").arg(key, attr(value));
    return open + QLatin1Char('>') + clean(text) + QStringLiteral("</cortland>");
}

QString lastLines(const QString& screen, int count, int maxChars) {
    QStringList kept;
    const QStringList lines = screen.split(QLatin1Char('\n'));
    for (int i = lines.size() - 1; i >= 0 && kept.size() < count; --i) {
        const QString line = lines[i].trimmed();
        if (!line.isEmpty()) kept.prepend(line);
    }
    QString out = kept.join(QStringLiteral(" · "));
    if (out.size() > maxChars) out = QStringLiteral("…") + out.right(maxChars - 1);
    return out;
}

QString exitReport(int exitCode, const QString& screen, const QString& readTarget) {
    QString head = exitCode < 0 ? QStringLiteral("ended without an exit code (it couldn't start, or was closed).")
                                : QStringLiteral("exited %1.").arg(exitCode);
    const QString tail = lastLines(screen);
    if (!tail.isEmpty()) {
        head += QStringLiteral(" Last lines: ") + tail;
        if (!tail.endsWith(QLatin1Char('.'))) head += QLatin1Char('.');
    }
    return head + QStringLiteral(" Read more: cortland-ctl pane read %1 --source recent").arg(readTarget);
}

QString paneForPid(qint64 pid, const QHash<qint64, QString>& panePids, const std::function<qint64(qint64)>& parentOf) {
    for (int step = 0; pid > 1 && step < 64; ++step) {
        if (const auto it = panePids.constFind(pid); it != panePids.constEnd()) return it.value();
        pid = parentOf(pid);
    }
    return {};
}

qint64 procParent(qint64 pid) {
    QFile f(QStringLiteral("/proc/%1/stat").arg(pid));
    if (!f.open(QIODevice::ReadOnly)) return 0;
    const QByteArray stat = f.readAll();
    // "pid (comm) state ppid …": comm may hold spaces or parentheses, so
    // read after the last ')'.
    const qsizetype close = stat.lastIndexOf(')');
    if (close < 0) return 0;
    const QList<QByteArray> fields = stat.mid(close + 2).split(' ');
    return fields.size() > 1 ? fields[1].toLongLong() : 0;
}

}  // namespace agentmail
