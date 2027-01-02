#include "codexlogin.h"

#include "codexsandbox.h"

#include <QJsonDocument>
#include <QJsonObject>

namespace {

QByteArray message(const QJsonObject& o) { return QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n'; }

}  // namespace

CodexLogin::CodexLogin(const QString& base, const QString& home, std::function<bool()> needed,
                       std::function<QProcessEnvironment()> environment, QObject* parent)
    : LoginRenewal({QStringLiteral("Codex"), QStringLiteral("codex"), QStringLiteral("/.codex")}, base, home, std::move(needed),
                   std::move(environment), parent) {}

void CodexLogin::syncCopies() { codexsandbox::syncLogins(base(), home()); }
QByteArray CodexLogin::savedLogin() const { return codexsandbox::savedLogin(home()); }
std::optional<qint64> CodexLogin::expiryOf(const QByteArray& login) const { return codexsandbox::loginExpiry(login); }
bool CodexLogin::usable(const QByteArray& login) const { return codexsandbox::loginForSandbox(login).has_value(); }

bool CodexLogin::renewable(const QByteArray& login) const {
    return !QJsonDocument::fromJson(login).object().value(QStringLiteral("tokens")).toObject()
                .value(QStringLiteral("refresh_token")).toString().isEmpty();
}

QStringList CodexLogin::arguments() const {
    return {QStringLiteral("--disable"), QStringLiteral("plugins"), QStringLiteral("--disable"),
            QStringLiteral("apps"), QStringLiteral("-c"), QStringLiteral("analytics.enabled=false"),
            QStringLiteral("-c"), QStringLiteral("mcp_servers={}"), QStringLiteral("app-server")};
}

void CodexLogin::prepareEnvironment(QProcessEnvironment& env) const {
    // Any of these would be used in place of the saved login.
    for (const char* name : {"OPENAI_API_KEY", "CODEX_API_KEY", "CODEX_ACCESS_TOKEN"}) env.remove(QLatin1String(name));
    env.insert(QStringLiteral("CODEX_HOME"), home() + QStringLiteral("/.codex"));
}

void CodexLogin::started(QProcess& codex) {
    codex.write(message({{QStringLiteral("id"), 1},
                         {QStringLiteral("method"), QStringLiteral("initialize")},
                         {QStringLiteral("params"),
                          QJsonObject{{QStringLiteral("clientInfo"), QJsonObject{{QStringLiteral("name"), QStringLiteral("cortland")},
                                                                                 {QStringLiteral("version"), QStringLiteral("1")}}}}}}));
}

void CodexLogin::readReply(QProcess& codex) {
    while (codex.canReadLine()) {
        const int id = QJsonDocument::fromJson(codex.readLine()).object().value(QStringLiteral("id")).toInt();
        if (id == 1) {
            codex.write(message({{QStringLiteral("method"), QStringLiteral("initialized")}}));
            codex.write(message({{QStringLiteral("id"), 2},
                                 {QStringLiteral("method"), QStringLiteral("account/read")},
                                 {QStringLiteral("params"), QJsonObject{{QStringLiteral("refreshToken"), true}}}}));
        } else if (id == 2) {
            // Whatever it answers: what counts is what it saved. It ends once
            // nothing more can be asked.
            codex.closeWriteChannel();
        }
    }
}
