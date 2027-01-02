#include "groklogin.h"

#include "groksandbox.h"

GrokLogin::GrokLogin(const QString& base, const QString& home, std::function<bool()> needed,
                     std::function<QProcessEnvironment()> environment, QObject* parent)
    : LoginRenewal({QStringLiteral("Grok"), QStringLiteral("grok"), QStringLiteral("/.grok")}, base, home, std::move(needed),
                   std::move(environment), parent) {}

void GrokLogin::syncCopies() { groksandbox::syncLogins(base(), home()); }
QByteArray GrokLogin::savedLogin() const { return groksandbox::savedLogin(home()); }
std::optional<qint64> GrokLogin::expiryOf(const QByteArray& login) const { return groksandbox::loginExpiry(login); }
bool GrokLogin::usable(const QByteArray& login) const { return groksandbox::loginForSandbox(login).has_value(); }
bool GrokLogin::renewable(const QByteArray& login) const { return groksandbox::canRenew(login); }

QStringList GrokLogin::arguments() const { return {QStringLiteral("models")}; }

void GrokLogin::prepareEnvironment(QProcessEnvironment& env) const {
    // Any of these would be used in place of the saved login, or keep it elsewhere.
    for (const QString& name : env.keys())
        if (name.startsWith(QLatin1String("GROK_AUTH"))) env.remove(name);
    for (const char* name : {"XAI_API_KEY", "GROK_CODE_XAI_API_KEY", "GROK_DEPLOYMENT_KEY"}) env.remove(QLatin1String(name));
    // The one the copies are of, whichever account a `grok` on PATH would choose.
    env.insert(QStringLiteral("GROK_HOME"), home() + QStringLiteral("/.grok"));
    // Far more than LoginRenewal::Limits::aheadSeconds: with more time left than
    // this, nothing is renewed.
    env.insert(QStringLiteral("GROK_AUTH_EARLY_INVALIDATION_SECS"), QStringLiteral("10800"));
    env.insert(QStringLiteral("GROK_DISABLE_AUTOUPDATER"), QStringLiteral("1"));
}

void GrokLogin::aboutToStart(QProcess& grok) {
    grok.setStandardInputFile(QProcess::nullDevice());
    // What it prints says nothing: it can call itself signed out as it renews.
    grok.setStandardOutputFile(QProcess::nullDevice());
}
