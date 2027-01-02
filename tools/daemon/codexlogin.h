#pragma once

#include "loginrenewal.h"

// Codex's login (codexsandbox::syncLogins), renewed through its app server.
class CodexLogin : public LoginRenewal {
    Q_OBJECT
public:
    CodexLogin(const QString& base, const QString& home, std::function<bool()> needed,
               std::function<QProcessEnvironment()> environment, QObject* parent = nullptr);

protected:
    void syncCopies() override;
    QByteArray savedLogin() const override;
    std::optional<qint64> expiryOf(const QByteArray& login) const override;
    bool usable(const QByteArray& login) const override;
    bool renewable(const QByteArray& login) const override;
    QStringList arguments() const override;
    void prepareEnvironment(QProcessEnvironment& env) const override;
    void started(QProcess& codex) override;
    void readReply(QProcess& codex) override;
};
