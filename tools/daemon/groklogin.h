#pragma once

#include "loginrenewal.h"

// Grok's login (groksandbox::syncLogins). Grok renews one by itself when it's
// about to expire, whatever it was started for; a variable of its own makes that
// any with less than three hours left. So it's asked for its list of models, the
// least it can do that needs a login.
class GrokLogin : public LoginRenewal {
    Q_OBJECT
public:
    GrokLogin(const QString& base, const QString& home, std::function<bool()> needed,
              std::function<QProcessEnvironment()> environment, QObject* parent = nullptr);

protected:
    void syncCopies() override;
    QByteArray savedLogin() const override;
    std::optional<qint64> expiryOf(const QByteArray& login) const override;
    bool usable(const QByteArray& login) const override;
    bool renewable(const QByteArray& login) const override;
    QStringList arguments() const override;
    void prepareEnvironment(QProcessEnvironment& env) const override;
    void aboutToStart(QProcess& grok) override;
};
