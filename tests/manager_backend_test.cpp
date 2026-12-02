/* The manager backend without its window (tests/manager_backend_test.sh): a failing app reports why, a stopped one does not, per-app options reach
   the environment (NT_DIRECT), and Kill all kills every nekoNT process. Fake ntlayer programs in a scratch folder; never the user's environment. */
#include <QCoreApplication>
#include <QGuiApplication>
#include <QEventLoop>
#include <QTimer>
#include <QFile>
#include <QDir>
#include <QVariantMap>
#include <cstdio>
#include <cstdlib>
#include "backend.h"
static int fails = 0;
#define CHECK(c) do { if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } else printf("ok   %s\n", #c); } while (0)
static void wait(Backend &b, bool *flag, int ms) { QEventLoop l; QTimer t; t.setSingleShot(true); QObject::connect(&t, &QTimer::timeout, &l, &QEventLoop::quit);
    QObject::connect(&b, &Backend::appsChanged, &l, [&] { if (*flag) l.quit(); }); t.start(ms); QEventLoop *lp = &l; (void)lp; l.exec(); }
int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
    QString bin = qEnvironmentVariable("NEKONT_BIN");
    Backend b;
    // 1: failing launch
    QString id; b.addPortable("/nonexistent/Game.exe", "Game"); id = b.apps().last().toMap()["id"].toString();
    bool failed = false; QString det; int code = 0; bool crashed = true;
    QObject::connect(&b, &Backend::appFailed, [&](const QString &, const QString &n, int c, bool cr, int, const QString &d) { failed = true; det = d; code = c; crashed = cr; CHECK(n == "Game"); });
    QFile f(bin + "/ntlayer"); f.open(QIODevice::WriteOnly); f.write("#!/bin/sh\necho '[fatal] something broke'; echo 'nothing'; echo \"NT_DIRECT=$NT_DIRECT\" >&2; exit 3\n"); f.close(); f.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner);
    b.setAppOption(id, "direct", true); b.setAppOption(id, "directExes", "Wow.exe, Other.exe");
    b.launch(id); QTimer::singleShot(100, [&]{}); { QEventLoop l; QTimer::singleShot(2500, &l, &QEventLoop::quit); QObject::connect(&b, &Backend::appExited, &l, &QEventLoop::quit); l.exec(); }
    CHECK(failed); CHECK(code == 3); CHECK(!crashed); CHECK(det.contains("[fatal] something broke"));
    CHECK(b.logTail(id).contains("NT_DIRECT=Wow.exe,Other.exe"));
    // direct off: no NT_DIRECT
    b.setAppOption(id, "direct", false); failed = false; b.launch(id); { QEventLoop l; QTimer::singleShot(2500, &l, &QEventLoop::quit); QObject::connect(&b, &Backend::appExited, &l, &QEventLoop::quit); l.exec(); }
    CHECK(b.logTail(id).contains("NT_DIRECT=\n") || b.logTail(id).contains("NT_DIRECT="));
    CHECK(!b.logTail(id).contains("NT_DIRECT=Wow"));
    // 2: user stop is not a failure
    QFile g(bin + "/ntlayer"); g.open(QIODevice::WriteOnly); g.write("#!/bin/sh\nexec sleep 30\n"); g.close(); g.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner);
    failed = false; b.launch(id); { QEventLoop l; QTimer::singleShot(400, &l, &QEventLoop::quit); l.exec(); }
    CHECK(b.isRunning(id)); b.stop(id); { QEventLoop l; QTimer::singleShot(2500, &l, &QEventLoop::quit); QObject::connect(&b, &Backend::appExited, &l, &QEventLoop::quit); l.exec(); }
    CHECK(!b.isRunning(id)); CHECK(!failed);
    // 3: ntlayer missing -> failure to start
    QFile::remove(bin + "/ntlayer"); QFile h(bin + "/ntlayer"); h.open(QIODevice::WriteOnly); h.write("not executable"); h.close();
    failed = false; b.launch(id); { QEventLoop l; QTimer::singleShot(1500, &l, &QEventLoop::quit); l.exec(); }
    CHECK(failed); CHECK(code == -1); CHECK(det.contains("could not be started"));
    // 4: kill all. It kills every nekoNT process of this user, so it runs only when none is running; the victim is a stand-in named ntlayer
    if (b.nekontProcessCount() != 0) { printf("skip kill-all: real nekoNT processes are running\n"); printf(fails ? "TEST FAILED\n" : "ALL OK (kill-all skipped)\n"); return fails != 0; }
    QFile::remove(bin + "/ntlayer"); QFile::copy(qEnvironmentVariable("NEKONT_TEST_STANDIN"), bin + "/ntlayer");
    QProcess *dummy = new QProcess; dummy->start(bin + "/ntlayer", {"60"}); dummy->waitForStarted();
    CHECK(b.nekontProcessCount() == 1); int kn = b.killAll(); printf("killAll=%d\n", kn); CHECK(kn == 1); CHECK(b.nekontProcessCount() == 0); dummy->waitForFinished(3000); printf("exit=%d status=%d\n", dummy->exitCode(), (int)dummy->exitStatus()); CHECK(dummy->exitStatus() == QProcess::CrashExit);
    printf(fails ? "TEST FAILED\n" : "ALL OK\n"); return fails != 0;
}
