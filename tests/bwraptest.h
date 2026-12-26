// For the tests that start a real sandbox: whether bwrap can, here.
//
// REQUIRE_BWRAP() at the top of a test (or before the part that needs one)
// skips it with the reason when bwrap isn't installed or can't make a sandbox.
// With CORTLAND_REQUIRE_BWRAP=1, as in CI, it fails instead, so a machine that
// is meant to run these tests can't pass by skipping them.
#pragma once
#include <QProcess>
#include <QtTest>

#include "sandbox.h"

namespace bwraptest {

// Why bwrap can't start a sandbox here; empty when it can. It tries what
// Sandbox::buildArgs asks for, offline too: a container or a kernel setting can
// allow a user namespace and still refuse the new /proc or the network's.
inline QString unusable() {
    const QString bwrap = Sandbox::bwrapPath();
    if (bwrap.isEmpty()) return QStringLiteral("bubblewrap (bwrap) isn't installed");
    QProcess probe;
    probe.setProcessChannelMode(QProcess::MergedChannels);
    probe.start(bwrap, {"--ro-bind", "/", "/", "--dev", "/dev", "--proc", "/proc", "--tmpfs", "/tmp", "--unshare-net",
                        "--unshare-pid", "--unshare-ipc", "--die-with-parent", "--", "/bin/true"});
    if (!probe.waitForFinished(10000))
        return QStringLiteral("bwrap can't create a sandbox here: %1").arg(probe.errorString());
    if (probe.exitStatus() != QProcess::NormalExit || probe.exitCode() != 0)
        return QStringLiteral("bwrap can't create a sandbox here: %1")
            .arg(QString::fromUtf8(probe.readAll()).trimmed());
    return {};
}

inline bool required() {
    const QByteArray v = qgetenv("CORTLAND_REQUIRE_BWRAP");
    return !v.isEmpty() && v != "0";
}

}  // namespace bwraptest

// Macros, as QSKIP and QFAIL return from the test function they're in.
#define REQUIRE_BWRAP()                                                              \
    do {                                                                             \
        if (const QString why = bwraptest::unusable(); !why.isEmpty()) NO_BWRAP(why); \
    } while (false)

// For a test that checks more than the sandbox: it asks unusable() first, does
// what it can without one, and ends with this, given that reason.
#define NO_BWRAP(why)                                                                          \
    do {                                                                                       \
        if (bwraptest::required()) QFAIL(qPrintable("CORTLAND_REQUIRE_BWRAP is set: " + (why))); \
        QSKIP(qPrintable(why));                                                                \
    } while (false)
