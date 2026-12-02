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
#include <QElapsedTimer>
#include <QFileInfo>
#include <functional>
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
    // 5: installing and updating (fake releases on file:// URLs; HOME and the install folder are scratch)
    {
        const QString fix = qEnvironmentVariable("NEKONT_TEST_FIX"), root = qEnvironmentVariable("NEKONT_INSTALL_DIR"), home = qEnvironmentVariable("HOME");
        auto until = [&](std::function<bool()> ok, int ms) { QElapsedTimer t; t.start(); while (!ok() && t.elapsed() < ms) QCoreApplication::processEvents(QEventLoop::AllEvents, 50); return ok(); };
        auto state = [&] { return b.update()["state"].toString(); };
        auto busy = [&] { return b.update()["busy"].toBool(); };
        auto readFile = [](const QString &p) { QFile f(p); f.open(QIODevice::ReadOnly); return QString::fromUtf8(f.readAll()).trimmed(); };
        // no release has a package -> "none"; an error is reported, not thrown
        qputenv("NEKONT_RELEASES_URL", ("file://" + fix + "/none.json").toUtf8()); b.checkForUpdates(); CHECK(until([&] { return state() == "none"; }, 5000));
        qputenv("NEKONT_RELEASES_URL", ("file://" + fix + "/missing.json").toUtf8()); b.checkForUpdates(); CHECK(until([&] { return state() == "error"; }, 5000));
        // the first release
        qputenv("NEKONT_RELEASES_URL", ("file://" + fix + "/r1.json").toUtf8()); b.checkForUpdates(); CHECK(until([&] { return state() == "available"; }, 5000));
        CHECK(b.update()["version"].toString() == "9.9.9");
        b.installUpdate(); CHECK(until([&] { return state() == "installed"; }, 15000));
        CHECK(readFile(root + "/VERSION") == "9.9.9"); CHECK(!QFileInfo(root + ".old").exists());
        CHECK(QFileInfo(home + "/.local/bin/nekont-manager").isSymLink() && QFile::symLinkTarget(home + "/.local/bin/nekont-manager") == root + "/nekont-manager");
        CHECK(readFile(qEnvironmentVariable("XDG_DATA_HOME") + "/applications/nekont.desktop").contains("Exec=" + root + "/nekont-manager"));
        CHECK(b.install()["installed"].toBool());
        // a download that does not match its SHA256SUMS is refused and leaves the install alone
        qputenv("NEKONT_RELEASES_URL", ("file://" + fix + "/rbad.json").toUtf8()); b.checkForUpdates(); CHECK(until([&] { return state() == "available"; }, 5000));
        b.installUpdate(); CHECK(until([&] { return state() == "error"; }, 15000)); CHECK(b.update()["error"].toString().contains("SHA256"));
        CHECK(readFile(root + "/VERSION") == "9.9.9");
        // a release without SHA256SUMS is not installed
        qputenv("NEKONT_RELEASES_URL", ("file://" + fix + "/rnosums.json").toUtf8()); b.checkForUpdates(); CHECK(until([&] { return state() == "available"; }, 5000));
        b.installUpdate(); CHECK(until([&] { return state() == "error"; }, 5000)); CHECK(b.update()["error"].toString().contains("SHA256SUMS"));
        // a newer release replaces it, keeps the old one, and rolling back and forth swaps them
        qputenv("NEKONT_RELEASES_URL", ("file://" + fix + "/r2.json").toUtf8()); b.checkForUpdates(); CHECK(until([&] { return state() == "available"; }, 5000));
        CHECK(b.update()["version"].toString() == "9.9.10");
        b.installUpdate(); CHECK(until([&] { return state() == "installed"; }, 15000));
        CHECK(readFile(root + "/VERSION") == "9.9.10"); CHECK(readFile(root + ".old/VERSION") == "9.9.9");
        b.rollbackUpdate(); CHECK(readFile(root + "/VERSION") == "9.9.9"); CHECK(readFile(root + ".old/VERSION") == "9.9.10");
        b.rollbackUpdate(); CHECK(readFile(root + "/VERSION") == "9.9.10");
        // an archive that reaches outside its folder is refused
        qputenv("NEKONT_RELEASES_URL", ("file://" + fix + "/revil.json").toUtf8()); b.checkForUpdates(); CHECK(until([&] { return state() == "available"; }, 5000));
        b.installUpdate(); CHECK(until([&] { return state() == "error"; }, 15000)); CHECK(b.update()["error"].toString().contains("layout"));
        CHECK(readFile(root + "/VERSION") == "9.9.10");
        // installHere: copy the package this manager runs from (NEKONT_BIN/..) to a fresh install folder
        QDir(root).removeRecursively(); QDir(root + ".old").removeRecursively();
        CHECK(!b.install()["installed"].toBool()); CHECK(!b.install()["runningInstalled"].toBool());
        qputenv("NEKONT_BIN", (qEnvironmentVariable("NEKONT_TEST_PKG") + "/bin").toUtf8());
        b.installHere(); CHECK(until([&] { return b.install()["installed"].toBool() && !b.busy(); }, 15000)); QCoreApplication::processEvents();
        CHECK(QFileInfo(root + "/share/nekont/runtime/c").isDir());
        CHECK(QFile::symLinkTarget(home + "/.local/bin/nekont") == root + "/nekont");
        (void)busy;
    }
    // 4: kill all. It kills every nekoNT process of this user, so it runs only when none is running; the victim is a stand-in named ntlayer
    if (b.nekontProcessCount() != 0) { printf("skip kill-all: real nekoNT processes are running\n"); printf(fails ? "TEST FAILED\n" : "ALL OK (kill-all skipped)\n"); return fails != 0; }
    QFile::remove(bin + "/ntlayer"); QFile::copy(qEnvironmentVariable("NEKONT_TEST_STANDIN"), bin + "/ntlayer");
    QProcess *dummy = new QProcess; dummy->start(bin + "/ntlayer", {"60"}); dummy->waitForStarted();
    CHECK(b.nekontProcessCount() == 1); int kn = b.killAll(); printf("killAll=%d\n", kn); CHECK(kn == 1); CHECK(b.nekontProcessCount() == 0); dummy->waitForFinished(3000); printf("exit=%d status=%d\n", dummy->exitCode(), (int)dummy->exitStatus()); CHECK(dummy->exitStatus() == QProcess::CrashExit);
    printf(fails ? "TEST FAILED\n" : "ALL OK\n"); return fails != 0;
}
