#include "sshhosts.h"

#include <QDir>
#include <QFile>
#include <QRegularExpression>

namespace sshhosts {

bool isPlausibleHost(const QString& alias) {
    if (alias.isEmpty() || alias.startsWith('-')) return false;
    for (const QChar c : alias) {
        const char16_t u = c.unicode();
        const bool ok = (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || u == '.' ||
                        u == '-' || u == '_';
        if (!ok) return false;
    }
    return true;
}

QVector<Host> parse(const QString& text, const std::function<QStringList(const QString&)>& readInclude, int depth) {
    QVector<Host> hosts;
    // The hosts the current `Host` block names, which its HostName and User
    // lines describe.
    QList<int> block;
    static const QRegularExpression split(R"([\s=]+)");
    for (const QString& raw : text.split('\n')) {
        const QString line = raw.trimmed();
        if (line.isEmpty() || line.startsWith('#')) continue;
        QStringList words = line.split(split, Qt::SkipEmptyParts);
        if (words.isEmpty()) continue;
        const QString key = words.takeFirst().toLower();
        if (key == "host") {
            block.clear();
            for (const QString& pattern : words) {
                if (pattern.contains('*') || pattern.contains('?') || pattern.startsWith('!')) continue;
                block << int(hosts.size());
                hosts.push_back({pattern, {}, {}});
            }
        } else if (key == "match") {
            block.clear();
        } else if (key == "hostname" && !words.isEmpty()) {
            for (int i : block)
                if (hosts[i].hostName.isEmpty()) hosts[i].hostName = words.first();
        } else if (key == "user" && !words.isEmpty()) {
            for (int i : block)
                if (hosts[i].user.isEmpty()) hosts[i].user = words.first();
        } else if (key == "include" && readInclude && depth < 8) {
            for (const QString& pattern : words)
                for (const QString& included : readInclude(pattern)) hosts += parse(included, readInclude, depth + 1);
        }
    }
    return hosts;
}

QVector<Host> load(const QString& home) {
    const QString sshDir = home + "/.ssh";
    const auto read = [](const QString& path) {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
    };
    const auto readInclude = [&](const QString& pattern) {
        QString p = pattern;
        if (p.startsWith("~/")) p = home + p.mid(1);
        else if (!p.startsWith('/')) p = sshDir + '/' + p;
        const QFileInfo info(p);
        QStringList texts;
        const QFileInfoList files =
            QDir(info.path()).entryInfoList({info.fileName()}, QDir::Files | QDir::Readable, QDir::Name);
        for (const QFileInfo& f : files) texts << read(f.absoluteFilePath());
        return texts;
    };
    QVector<Host> out;
    // The first definition of an alias wins, as in ssh.
    for (const Host& h : parse(read(sshDir + "/config"), readInclude)) {
        bool seen = false;
        for (const Host& o : out) seen = seen || o.alias == h.alias;
        if (!seen) out.push_back(h);
    }
    return out;
}

}  // namespace sshhosts

QVariantList SshHosts::list() const {
    QVariantList out;
    for (const auto& h : sshhosts::load(QDir::homePath())) {
        if (!sshhosts::isPlausibleHost(h.alias)) continue;
        QString detail = h.hostName;
        if (!h.user.isEmpty()) detail = h.user + '@' + (detail.isEmpty() ? h.alias : detail);
        out << QVariantMap{{"alias", h.alias}, {"detail", detail}, {"command", "ssh " + h.alias}};
    }
    return out;
}
