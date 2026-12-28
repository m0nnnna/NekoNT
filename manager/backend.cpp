#include <QStorageInfo>
#include "backend.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QDirIterator>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QStandardPaths>
#include <QDateTime>
#include <QDesktopServices>
#include <QUrl>
#include <QUuid>
#include <QThread>
#include <QTimer>
#include <QPointer>
#include <QtEndian>
#include <QRegularExpression>
#include <QElapsedTimer>
#include <QClipboard>
#include <QGuiApplication>
#include <csignal>
#include <unistd.h>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QCryptographicHash>
#include <functional>

static QString dataHome() { return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + "/nekont"; }
static QString stateHome() { return QStandardPaths::writableLocation(QStandardPaths::GenericStateLocation) + "/nekont"; }

Backend::Backend(QObject *p) : QObject(p) {
    m_settings = {{"gpu", true}, {"dxvk", false}, {"audio", true}, {"seamless", true},
                  {"relmouse", true}, {"debug", false}, {"hostDrives", true}, {"extraEnv", QString()}};
    load();
    m_scanTimer = new QTimer(this); m_scanTimer->setInterval(3000);
    connect(m_scanTimer, &QTimer::timeout, this, [this] { scanShortcuts(); });
    scanShortcuts();
    if (!runtimeReady()) setStatus(tr("Runtime not found next to the manager. Reinstall nekoNT."));
}

QString Backend::binDir() const {
    QString e = qEnvironmentVariable("NEKONT_BIN");
    return e.isEmpty() ? QCoreApplication::applicationDirPath() : e;
}
QString Backend::runtimeDir() const {
    QString e = qEnvironmentVariable("NEKONT_RUNTIME");
    if (!e.isEmpty()) return e;
    return QDir(binDir() + "/../share/nekont/runtime").absolutePath();
}
QString Backend::prefixDir() const { return dataHome() + "/prefix"; }
QString Backend::logDir() const { return stateHome() + "/logs"; }
bool Backend::runtimeReady() const {
    return QFileInfo::exists(binDir() + "/ntlayer") && QFileInfo(runtimeDir() + "/c").isDir();
}

void Backend::setStatus(const QString &s) { m_status = s; emit statusChanged(); }

void Backend::load() {
    QFile f(dataHome() + "/library.json");
    if (f.open(QIODevice::ReadOnly)) {
        auto o = QJsonDocument::fromJson(f.readAll()).object();
        m_apps = o["apps"].toArray().toVariantList();
        for (const auto &v : o["dismissed"].toArray()) m_dismissed << v.toString();
        const QJsonObject st = o["settings"].toObject();
        for (auto it = st.begin(); it != st.end(); ++it)
            m_settings[it.key()] = it.value().toVariant();
    }
    QFile c(QDir(binDir() + "/../share/nekont").absoluteFilePath("catalog.json"));
    if (!c.exists()) c.setFileName(QCoreApplication::applicationDirPath() + "/catalog.json");
    if (c.open(QIODevice::ReadOnly)) m_catalog = QJsonDocument::fromJson(c.readAll()).array().toVariantList();
}
void Backend::save() {
    QDir().mkpath(dataHome());
    QFile f(dataHome() + "/library.json");
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return;
    f.write(QJsonDocument(QJsonObject{{"apps", QJsonArray::fromVariantList(m_apps)},
                                      {"settings", QJsonObject::fromVariantMap(m_settings)},
                                      {"dismissed", QJsonArray::fromStringList(m_dismissed)}}).toJson());
}

QVariantMap *Backend::find(const QString &id) { return nullptr; }

// "C:\a\b" -> host path under prefix/c, matching each component case-insensitively (NT paths are). Empty if missing.
static QString resolveCI(const QString &root, QString nt) {
    nt.replace('/', '\\');
    if (nt.size() < 2 || nt[1] != ':' || nt[0].toUpper() != 'C') return QString();
    QString cur = root;
    for (const QString &c : nt.mid(2).split('\\', Qt::SkipEmptyParts)) {
        if (QFileInfo::exists(cur + "/" + c)) { cur += "/" + c; continue; }
        bool hit = false;
        for (const QString &e : QDir(cur).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System))
            if (!e.compare(c, Qt::CaseInsensitive)) { cur += "/" + e; hit = true; break; }
        if (!hit) return QString();
    }
    return cur;
}

// Copy the shipped runtime into the user's prefix on first use (reflink/hardlink where possible).
bool Backend::ensurePrefix() {
    if (QFileInfo(prefixDir() + "/c").isDir()) { topUpPrefix(); return true; }
    if (!runtimeReady()) { setStatus(tr("Runtime missing.")); return false; }
    setStatus(tr("Creating your Windows environment (first run only)..."));
    QDir().mkpath(dataHome());
    QProcess cp;
    cp.start("cp", {"-a", "--reflink=auto", runtimeDir(), prefixDir()});
    if (!cp.waitForFinished(-1) || cp.exitCode() != 0) {
        setStatus(tr("Could not create the environment: %1").arg(QString::fromLocal8Bit(cp.readAllStandardError())));
        return false;
    }
    return true;
}
// Files the release provisions into the runtime after the fact (runtime/provisioned.txt, e.g. the VC++ runtime from
// manager/tools/vcrt-provision.sh) are copied into prefixes created by older releases. Never overwrites: a file the user or an
// installer put there wins.
void Backend::topUpPrefix() {
    QFile m(runtimeDir() + "/provisioned.txt");
    if (!m.open(QIODevice::ReadOnly)) return;
    const QString pc = prefixDir() + "/c";
    int n = 0;
    for (const QByteArray &ln : m.readAll().split('\n')) {
        const QString rel = QString::fromUtf8(ln).trimmed();
        if (!rel.startsWith("c/") || rel.contains("..")) continue;
        const QString src = runtimeDir() + "/" + rel;
        if (!QFileInfo(src).isFile()) continue;
        const QString win = "C:" + rel.mid(1).replace('/', '\\');
        if (!resolveCI(pc, win).isEmpty()) continue;                    // already there (any case)
        const QString dirWin = win.left(win.lastIndexOf('\\'));
        const QString dir = resolveCI(pc, dirWin);
        if (dir.isEmpty()) continue;                                    // the prefix lacks the folder; leave it alone
        if (QFile::copy(src, dir + "/" + QFileInfo(rel).fileName())) n++;
    }
    if (n) setStatus(tr("Added %1 runtime files to your Windows environment.").arg(n));
}
void Backend::resetPrefix() {
    if (!m_procs.isEmpty()) { setStatus(tr("Close running apps first.")); return; }
    QDir(prefixDir()).removeRecursively();
    m_apps.erase(std::remove_if(m_apps.begin(), m_apps.end(), [](const QVariant &v) { return v.toMap()["kind"] == "installed"; }), m_apps.end());
    m_dismissed.clear();
    save(); emit appsChanged(); setStatus(tr("Environment reset."));
}

QProcessEnvironment Backend::buildEnv(const QVariantMap &app) const {
    auto env = QProcessEnvironment::systemEnvironment();
    env.insert("NT_WIN32K", "1"); env.insert("NT_W32K_SESSION", "1"); env.insert("NT_SESSION", "1");
    env.insert("NT_PRESENT", "1"); env.insert("NT_VIEWER", binDir());
    if (!m_settings["debug"].toBool() && !app["_verbose"].toBool()) env.insert("NT_QUIET", "1");
    else env.insert("NT_SLOWCALL", "500");
    auto opt = [&](const char *k) { return app.contains(k) ? app[k].toBool() : m_settings[k].toBool(); };
    if (opt("gpu")) env.insert("NT_GPU", "1");
    if (opt("gpu") && opt("dxvk")) env.insert("NT_DXVK", "1");
    // The direct Vulkan driver (ntlayer-direct) runs the programs named in NT_DIRECT. Per app: the program the app starts, or the ones listed
    // (a launcher such as Battle.net starts the game, so it lists Wow.exe). Needs the GPU option.
    if (opt("gpu") && app["direct"].toBool()) {
        QString exes = app["directExes"].toString().split(QRegularExpression("[,;\\s]+"), Qt::SkipEmptyParts).join(',');
        if (exes.isEmpty()) {   // same default the Library page shows: Battle.net starts Wow.exe, anything else runs itself
            const QString e = app["exe"].toString();
            exes = e.contains("battle.net", Qt::CaseInsensitive) ? QStringLiteral("Wow.exe") : e.mid(e.lastIndexOf('\\') + 1);
        }
        if (!exes.isEmpty()) env.insert("NT_DIRECT", exes);
    }
    if (!m_settings["audio"].toBool()) env.insert("NT_AUDIO", "none");
    if (!m_settings["relmouse"].toBool()) env.insert("NT_RELMOUSE", "0");
    if (!m_settings["seamless"].toBool()) env.insert("NT_VIEW_DESKTOP", "1");
    if (app["kind"] == "portable") env.insert("NT_DRIVE_D", app["hostDir"].toString());
    if (!m_settings["hostDrives"].toBool()) env.insert("NT_HOSTDRIVES", "0");   // else Z: = host / plus E:.. for mounted disks (prefix/dosdevices)
    if (app.contains("cwd") && !app["cwd"].toString().isEmpty()) env.insert("NT_CWD", app["cwd"].toString());
    // "KEY=VALUE" lines, global then per-app
    for (const QString &blk : {m_settings["extraEnv"].toString(), app["env"].toString()})
        for (const QString &l : blk.split('\n', Qt::SkipEmptyParts)) {
            int i = l.indexOf('=');
            if (i > 0 && l.startsWith("NT")) env.insert(l.left(i).trimmed(), l.mid(i + 1).trimmed());
        }
    return env;
}

QSet<QString> Backend::scanExes() const {
    QSet<QString> r; QString root = prefixDir() + "/c";
    QDirIterator it(root, {"*.exe", "*.EXE"}, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        QString p = it.next();
        if (p.mid(root.size()).startsWith("/windows/", Qt::CaseInsensitive)) continue;
        r.insert("C:" + p.mid(root.size()).replace('/', '\\'));
    }
    return r;
}

// Minimal [MS-SHLLINK] reader: target path (LinkInfo local base path + suffix, else the env-var block), working dir, arguments.
struct Lnk { QString target, workDir, args; };
static bool parseLnk(const QString &file, Lnk &out) {
    QFile f(file); if (!f.open(QIODevice::ReadOnly) || f.size() > (1 << 20)) return false;
    const QByteArray b = f.readAll(); const int n = b.size();
    const uchar *d = reinterpret_cast<const uchar *>(b.constData());
    auto u16 = [&](int o) -> quint32 { return o >= 0 && o + 2 <= n ? qFromLittleEndian<quint16>(d + o) : 0; };
    auto u32 = [&](int o) -> quint32 { return o >= 0 && o + 4 <= n ? qFromLittleEndian<quint32>(d + o) : 0; };
    auto cstrA = [&](int o) { QByteArray r; while (o >= 0 && o < n && d[o]) r += char(d[o++]); return QString::fromLocal8Bit(r); };
    auto cstrW = [&](int o) { QString r; while (o >= 0 && o + 2 <= n && u16(o)) { r += QChar(char16_t(u16(o))); o += 2; } return r; };
    if (n < 0x4C || u32(0) != 0x4C) return false;
    const quint32 fl = u32(0x14); int off = 0x4C;
    if (fl & 0x1) off += 2 + int(u16(off));                             // LinkTargetIDList
    if (fl & 0x2) {                                                       // LinkInfo
        const int li = off; const quint32 sz = u32(li), hs = u32(li + 4), lf = u32(li + 8);
        if (lf & 1) {
            if (hs >= 0x24 && u32(li + 0x1C)) out.target = cstrW(li + int(u32(li + 0x1C))) + cstrW(li + int(u32(li + 0x20)));
            else out.target = cstrA(li + int(u32(li + 0x10))) + cstrA(li + int(u32(li + 0x18)));
        }
        off += int(sz);
    }
    const bool uni = fl & 0x80;
    auto sdata = [&]() { const int cnt = int(u16(off)); off += 2; QString r;
        for (int i = 0; i < cnt && off < n; i++) { r += uni ? QChar(char16_t(u16(off))) : QChar(d[off]); off += uni ? 2 : 1; }
        return r; };
    QString relPath;
    if (fl & 0x04) sdata();                                               // Name
    if (fl & 0x08) relPath = sdata();
    if (fl & 0x10) out.workDir = sdata();
    if (fl & 0x20) out.args = sdata();
    if (fl & 0x40) sdata();                                               // IconLocation
    if (out.target.isEmpty() && (fl & 0x200))                             // EnvironmentVariableDataBlock
        for (int o = off; o + 8 <= n; ) { const quint32 sz = u32(o); if (sz < 8) break;
            if (u32(o + 4) == 0xA0000001 && sz >= 0x314) { out.target = cstrW(o + 0x10C); if (out.target.isEmpty()) out.target = cstrA(o + 8); break; }
            o += int(sz); }
    static const QList<QPair<QString, QString>> env{{"%ProgramFiles(x86)%", "C:\\Program Files (x86)"}, {"%ProgramFiles%", "C:\\Program Files"},
        {"%ProgramData%", "C:\\ProgramData"}, {"%SystemDrive%", "C:"}, {"%SystemRoot%", "C:\\Windows"}, {"%windir%", "C:\\Windows"}};
    for (QString *s : {&out.target, &out.workDir})
        for (const auto &e : env) s->replace(e.first, e.second, Qt::CaseInsensitive);
    out.target.replace('/', '\\'); out.workDir.replace('/', '\\');
    if (out.target.isEmpty() && !relPath.isEmpty()) out.target = relPath; // resolved against the .lnk folder by the caller
    return !out.target.isEmpty();
}

// Installers announce what they installed with shortcuts. Every shortcut in the prefix's Start Menu / Desktop folders that is not
// one the runtime shipped, and points at an existing non-system .exe, becomes an "installed" app (once; removing it sticks).
int Backend::scanShortcuts() {
    const QString root = prefixDir() + "/c", rt = runtimeDir() + "/c";
    if (!QFileInfo(root).isDir() || !QFileInfo(rt).isDir()) return 0;   // need the runtime to tell shipped shortcuts apart
    QStringList dirs;
    if (QString p = resolveCI(root, "C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs"); !p.isEmpty()) dirs << p;
    if (QString u = resolveCI(root, "C:\\Users"); !u.isEmpty())
        for (const QString &usr : QDir(u).entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden)) {
            const QString un = "C:\\Users\\" + usr;
            for (const char *sub : {"\\Desktop", "\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs"})
                if (QString p = resolveCI(root, un + sub); !p.isEmpty()) dirs << p;
        }
    QSet<QString> have(m_dismissed.begin(), m_dismissed.end());
    for (const auto &e : m_apps) have.insert(e.toMap()["exe"].toString().toLower());
    int added = 0; QStringList names;
    for (const QString &dir : dirs) {
        QDirIterator it(dir, {"*.lnk", "*.LNK"}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString lp = it.next(), rel = lp.mid(root.size());
            if (QFileInfo::exists(rt + rel)) continue;                      // shipped with the runtime (LiberNT tools)
            const QString name = QFileInfo(lp).completeBaseName();
            if (name.contains("uninst", Qt::CaseInsensitive)) continue;
            Lnk l; if (!parseLnk(lp, l)) continue;
            if (l.target.size() < 2 || l.target[1] != ':') {               // relative target: against the .lnk's folder
                QString ntDir = "C:" + QFileInfo(rel).path(); ntDir.replace('/', '\\');
                l.target = ntDir + "\\" + l.target;
            }
            QString exe = QDir::cleanPath(l.target.replace('\\', '/')).replace('/', '\\');
            if (!exe.endsWith(".exe", Qt::CaseInsensitive) || exe.startsWith("C:\\Windows\\", Qt::CaseInsensitive)) continue;
            if (exe.mid(exe.lastIndexOf(QChar(0x5c)) + 1).contains("uninst", Qt::CaseInsensitive)) continue;
            const QString host = resolveCI(root, exe); if (host.isEmpty()) continue;
            exe = "C:" + host.mid(root.size()).replace('/', '\\');           // on-disk spelling
            if (have.contains(exe.toLower())) continue;
            have.insert(exe.toLower());
            QString cwd = l.workDir; while (cwd.endsWith('\\') && cwd.size() > 3) cwd.chop(1);
            if (cwd.isEmpty() || resolveCI(root, cwd).isEmpty()) cwd = exe.left(exe.lastIndexOf('\\'));
            QVariantMap a{{"id", QUuid::createUuid().toString(QUuid::Id128).left(8)}, {"name", name},
                          {"kind", "installed"}, {"exe", exe}, {"cwd", cwd}, {"auto", true}};
            if (!l.args.trimmed().isEmpty()) a["args"] = l.args.trimmed();
            m_apps << a; names << name; added++;
        }
    }
    if (added) { save(); emit appsChanged(); setStatus(tr("Added to Your apps: %1").arg(names.join(", "))); }
    return added;
}

void Backend::runNt(const QString &id, const QString &ntExe, const QString &args, const QVariantMap &app, bool installer) {
    if (!ensurePrefix()) return;
    if (m_procs.contains(id)) { setStatus(tr("Already running.")); return; }
    QDir().mkpath(logDir());
    auto *p = new QProcess(this);
    p->setProcessEnvironment(buildEnv(app));
    p->setWorkingDirectory(binDir());               // ntlayer looks for ntgpu beside itself
    QString log = logDir() + "/" + id + ".log";
    p->setStandardOutputFile(log); p->setStandardErrorFile(log, QIODevice::Append);
    QStringList a{prefixDir(), ntExe}; if (!args.isEmpty()) a << args.split(' ', Qt::SkipEmptyParts);
    const QString name = installer ? tr("The installer") : app["name"].toString();
    m_procs[id] = p; m_stopped.remove(id); m_startedMs[id] = QDateTime::currentMSecsSinceEpoch();
    if (installer) { m_before = scanExes(); m_busy = true; emit busyChanged(); m_scanTimer->start(); }
    auto cleanup = [=] { m_procs.remove(id); m_startedMs.remove(id); p->deleteLater();
                         if (installer) { m_scanTimer->stop(); m_busy = false; emit busyChanged(); } };
    // ntlayer itself could not be started (missing, not executable): finished() is not emitted then
    connect(p, &QProcess::errorOccurred, this, [=](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart) return;
        const QString why = p->errorString(); cleanup();
        setStatus(tr("%1 could not be started.").arg(name));
        emit appFailed(id, name, -1, false, 0, tr("ntlayer could not be started: %1\nLooked in: %2").arg(why, binDir()));
        emit appsChanged();
    });
    connect(p, &QProcess::finished, this, [=](int code, QProcess::ExitStatus st) {
        const int secs = int((QDateTime::currentMSecsSinceEpoch() - m_startedMs.value(id)) / 1000);
        const bool byUser = m_stopped.remove(id);
        cleanup();
        const int found = scanShortcuts();
        if (installer) {
            m_newExes = (scanExes() - m_before).values();
            m_newExes.sort();
            emit installFinished(m_newExes);
            if (!found) setStatus(tr("Installer finished (%1 new programs found).").arg(m_newExes.size()));
        } else if (!found) setStatus(code == 0 ? tr("Closed.") : tr("Exited with code %1. See Diagnostics for the log.").arg(code));
        const bool crashed = st == QProcess::CrashExit;
        if (!byUser && (crashed || code != 0)) {
            setStatus(tr("%1 stopped unexpectedly.").arg(name));
            emit appFailed(id, name, code, crashed, secs, failureDetails(id));
        }
        emit appExited(id, code); emit appsChanged();
    });
    p->start(binDir() + "/ntlayer", a);
    setStatus(tr("Running..."));
    emit appsChanged();
}

// The lines of an app's log that say what went wrong (the log is nearly empty unless verbose logging is on).
QString Backend::failureDetails(const QString &id) const {
    static const QRegularExpression interesting("\\[fatal\\]|SEGV|WATCHDOG|unimplemented|cannot |can't |not found|failed|error|exception|crash", QRegularExpression::CaseInsensitiveOption);
    QStringList hits;
    for (const QString &l : logTail(id, 400).split('\n'))
        if (l != "<SEGV>" && interesting.match(l).hasMatch()) hits << l.trimmed().left(240);
    if (hits.size() > 14) hits = hits.mid(hits.size() - 14);
    return hits.join('\n');
}

void Backend::installExe(const QString &setupPath) {
    // The installer sees the host folder as D: so it can read sibling files (.msi, data cabs).
    QFileInfo fi(setupPath);
    QVariantMap app{{"kind", "portable"}, {"hostDir", fi.absolutePath()}, {"cwd", "D:\\"}};
    runNt("installer", "D:\\" + fi.fileName(), "", app, true);
}
void Backend::addPortable(const QString &exePath, const QString &name) {
    QFileInfo fi(exePath);
    QVariantMap a{{"id", QUuid::createUuid().toString(QUuid::Id128).left(8)}, {"name", name.isEmpty() ? fi.completeBaseName() : name},
                  {"kind", "portable"}, {"hostDir", fi.absolutePath()}, {"exe", "D:\\" + fi.fileName()}, {"cwd", "D:\\"}};
    m_apps << a; save(); emit appsChanged();
}
void Backend::addInstalled(const QString &ntPath, const QString &name) {
    QString base = ntPath.mid(ntPath.lastIndexOf('\\') + 1); base.chop(4);
    int i = ntPath.lastIndexOf('\\');
    QVariantMap a{{"id", QUuid::createUuid().toString(QUuid::Id128).left(8)}, {"name", name.isEmpty() ? base : name},
                  {"kind", "installed"}, {"exe", ntPath}, {"cwd", ntPath.left(i)}};
    m_dismissed.removeAll(ntPath.toLower());
    m_apps << a; save(); emit appsChanged();
}
void Backend::removeApp(const QString &id) {
    for (int i = 0; i < m_apps.size(); ++i) if (m_apps[i].toMap()["id"] == id) {
        const auto m = m_apps[i].toMap();
        if (m["kind"] == "installed") m_dismissed << m["exe"].toString().toLower();   // don't re-add it from its shortcut
        m_apps.removeAt(i); break; }
    save(); emit appsChanged();
}
void Backend::setAppOption(const QString &id, const QString &key, const QVariant &v) {
    for (auto &e : m_apps) { auto m = e.toMap(); if (m["id"] == id) { m[key] = v; e = m; } }
    save(); emit appsChanged();
}
void Backend::launch(const QString &id) {
    for (const auto &e : m_apps) { auto m = e.toMap();
        if (m["id"] == id) { runNt(id, m["exe"].toString(), m["args"].toString(), m, false); return; } }
}
// SIGTERM is graceful: ntlayer posts WM_CLOSE to the app's top-level windows so it can flush its settings (CEF profile,
// registry), and exits hard itself after NT_TERM_GRACE (8 s). Kill only if it is still around well after that.
void Backend::stop(const QString &id) {
    auto *p = m_procs.value(id); if (!p) return;
    m_stopped.insert(id);
    p->terminate();
    QPointer<QProcess> w(p);
    QTimer::singleShot(15000, this, [w] { if (w && w->state() != QProcess::NotRunning) w->kill(); });
}

void Backend::launchVerbose(const QString &id) {
    for (const auto &e : m_apps) { auto m = e.toMap();
        if (m["id"] == id) { m["_verbose"] = true; QFile::remove(logDir() + "/" + id + ".log"); runNt(id, m["exe"].toString(), m["args"].toString(), m, false); return; } }
}

// Every process of this user whose program is one of nekoNT's, found by what /proc/<pid>/exe points at (the processes rename themselves, so
// their names say nothing). Not only the ones this manager started.
static QList<qint64> nekontPids() {
    static const QSet<QString> ours{"ntlayer", "ntlayer-direct", "ntgpu", "ntview-wl", "ntview"};
    QList<qint64> r;
    for (const QString &d : QDir("/proc").entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        bool num = false; const qint64 pid = d.toLongLong(&num);
        if (!num || pid == QCoreApplication::applicationPid()) continue;
        QString exe = QFile::symLinkTarget("/proc/" + d + "/exe");
        if (exe.endsWith(" (deleted)")) exe.chop(10);                    // a binary replaced while it runs
        if (!ours.contains(exe.mid(exe.lastIndexOf('/') + 1))) continue;
        if (QFileInfo("/proc/" + d).ownerId() != getuid()) continue;
        r << pid;
    }
    return r;
}
int Backend::nekontProcessCount() const { return int(nekontPids().size()); }
int Backend::killAll() {
    QList<qint64> pids = nekontPids();
    for (auto it = m_procs.begin(); it != m_procs.end(); ++it) m_stopped.insert(it.key());   // their ending is not a failure
    for (qint64 pid : pids) ::kill(pid_t(pid), SIGKILL);
    for (int i = 0; i < 40 && !nekontPids().isEmpty(); ++i) QThread::msleep(50);   // up to 2 s for the kernel to reap them
    if (nekontPids().isEmpty()) {   // nothing left that could use them: the named-object folders a killed run leaves behind
        const QString pat = QString("nekont-ns-%1-*").arg(getuid());
        for (const QString &d : QDir("/dev/shm").entryList({pat}, QDir::Dirs | QDir::NoDotAndDotDot)) QDir("/dev/shm/" + d).removeRecursively();
    }
    setStatus(pids.isEmpty() ? tr("No nekoNT processes were running.") : tr("Stopped %1 nekoNT processes.").arg(pids.size()));
    emit appsChanged();
    return int(pids.size());
}
bool Backend::dxvkAvailable() const {
    return QFileInfo::exists(prefixDir() + "/dxvk/x64/dxgi.dll") ||
           (!QFileInfo::exists(prefixDir() + "/c") && QFileInfo::exists(runtimeDir() + "/dxvk/x64/dxgi.dll"));
}
bool Backend::directAvailable() const { return QFileInfo(binDir() + "/ntlayer-direct").isExecutable(); }
void Backend::copyText(const QString &t) const { if (auto *cb = QGuiApplication::clipboard()) cb->setText(t); }

QString Backend::logTail(const QString &id, int lines) const {
    QFile f(logDir() + "/" + id + ".log");
    if (!f.open(QIODevice::ReadOnly)) return QString();
    f.seek(qMax<qint64>(0, f.size() - 64 * 1024));
    auto l = QString::fromUtf8(f.readAll()).split('\n');
    return l.mid(qMax(0, l.size() - lines)).join('\n');
}
void Backend::openLogs() const { QDir().mkpath(logDir()); QDesktopServices::openUrl(QUrl::fromLocalFile(logDir())); }
// Drive letters are symlinks prefix/dosdevices/<l>: -> host dir (z: -> / by default); add, retarget or delete them there.
void Backend::openDrives() const {
    QString d = prefixDir() + "/dosdevices";
    if (!QFileInfo(d).isDir()) { QDir().mkpath(d); QFile::link("/", d + "/z:"); }   // what ntlayer seeds a new dosdevices with
    QDesktopServices::openUrl(QUrl::fromLocalFile(d));
}
QVariantList Backend::mountedDrives() const {
    QVariantList r;
    for (const QStorageInfo &si : QStorageInfo::mountedVolumes()) {
        if (!si.isValid() || !si.isReady()) continue;
        QString root = si.rootPath(), fs = QString::fromUtf8(si.fileSystemType());
        if (root == "/" || root.startsWith("/boot") || root.startsWith("/snap") || root.startsWith("/sys") || root.startsWith("/proc")
            || root.startsWith("/dev") || root.startsWith("/run/user") || fs.startsWith("tmpfs") || fs == "squashfs" || fs == "overlay") continue;
        QString n = si.displayName(); if (n.isEmpty() || n == root) n = QFileInfo(root).fileName();
        r << QVariantMap{{"name", n + "  (" + root + ")"}, {"url", QUrl::fromLocalFile(root).toString()}};
    }
    // Network shares connected from the desktop (GVFS): one FUSE mount under /run/user, one directory per share, named
    // "smb-share:server=host,share=name[,user=..]", "sftp:host=..", ...
    const QString gvfs = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation) + "/gvfs";
    for (const QString &d : QDir(gvfs).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)) {
        const QString type = d.section(':', 0, 0);
        QHash<QString, QString> kv;
        for (const QString &part : d.section(':', 1).split(','))
            kv[part.section('=', 0, 0)] = QUrl::fromPercentEncoding(part.section('=', 1).toUtf8());
        QString n;
        if (type == "smb-share") n = QString("SMB: %1 on %2").arg(kv["share"], kv["server"]);
        else if (type == "sftp" || type == "ftp" || type == "dav" || type == "davs" || type == "nfs" || type == "afp-volume")
            n = QString("%1: %2").arg(type.section('-', 0, 0).toUpper(), kv.contains("host") ? kv["host"] : kv["server"]);
        else continue;                                                  // phones, cameras, trash, ...
        r << QVariantMap{{"name", n}, {"url", QUrl::fromLocalFile(gvfs + "/" + d).toString()}};
    }
    return r;
}
QString Backend::localPath(const QString &u) const { return QUrl(u).toLocalFile(); }

void Backend::setSetting(const QString &k, const QVariant &v) { m_settings[k] = v; save(); emit settingsChanged(); }

QVariantList Backend::runChecks() const {
    QVariantList r;
    auto add = [&](const QString &n, bool ok, const QString &d) { r << QVariantMap{{"name", n}, {"ok", ok}, {"detail", d}}; };
    for (const char *b : {"ntlayer", "ntview-wl", "ntgpu"})
        add(QString("Component: %1").arg(b), QFileInfo(binDir() + "/" + b).isExecutable(), binDir());
    add("Component: ntlayer-direct (optional)", true, directAvailable() ? binDir() : tr("not installed: the per-app Direct option has no effect"));
    add("Windows runtime files", QFileInfo(runtimeDir() + "/c").isDir(), runtimeDir());
    QFile v("/proc/version"); v.open(QIODevice::ReadOnly);
    add("Linux kernel", true, QString::fromUtf8(v.readAll()).section(' ', 2, 2));
    add("Wayland session", !qEnvironmentVariable("WAYLAND_DISPLAY").isEmpty(), qEnvironmentVariable("WAYLAND_DISPLAY"));
    add("Vulkan GPU driver", QFileInfo::exists("/usr/share/vulkan/icd.d") && !QDir("/usr/share/vulkan/icd.d").isEmpty(), "needed for the GPU option");
    add("Audio (pw-cat / aplay)", !QStandardPaths::findExecutable("pw-cat").isEmpty() || !QStandardPaths::findExecutable("aplay").isEmpty(), "");
    return r;
}

void Backend::exportReport() {
    QString out = QDir::homePath() + "/nekont-report-" + QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss") + ".tar.gz";
    QString tmp = stateHome() + "/report"; QDir(tmp).removeRecursively(); QDir().mkpath(tmp);
    QFile f(tmp + "/checks.txt"); f.open(QIODevice::WriteOnly);
    for (const auto &c : runChecks()) { auto m = c.toMap(); f.write(QString("%1 %2 %3\n").arg(m["ok"].toBool() ? "OK  " : "FAIL", m["name"].toString(), m["detail"].toString()).toUtf8()); }
    f.write(QString("version %1\n").arg(NEKONT_VERSION).toUtf8()); f.close();
    QProcess::execute("cp", {"-r", logDir(), tmp + "/logs"});
    QProcess::execute("tar", {"-czf", out, "-C", tmp, "."});
    emit reportReady(out); setStatus(tr("Report saved: %1").arg(out));
}

// ---------------------------------------------------------------------------------------------------------------------------------------
// Installing and updating nekoNT itself. A release package (manager/tools/package-release.sh) is a folder with bin/, share/nekont/runtime,
// the nekont and nekont-manager launchers and nekont.desktop; the install is that folder at ~/.local/opt/nekont. The Windows environment
// (the prefix) is not part of it and is never touched: programs, settings and saves stay where they are.
QString Backend::installRoot() const {
    const QString e = qEnvironmentVariable("NEKONT_INSTALL_DIR");
    return e.isEmpty() ? QDir::homePath() + "/.local/opt/nekont" : QDir::cleanPath(e);
}
QString Backend::packageRoot() const { return QDir(binDir() + "/..").canonicalPath(); }
QVariantMap Backend::install() const {
    const QString ic = QFileInfo(installRoot()).canonicalFilePath();
    return QVariantMap{{"version", QString(NEKONT_VERSION)}, {"installRoot", installRoot()}, {"runningFrom", packageRoot()},
        {"installed", QFileInfo(installRoot() + "/bin/nekont-manager").exists()},
        {"runningInstalled", !ic.isEmpty() && ic == packageRoot()},
        {"hasOld", QFileInfo(installRoot() + ".old").isDir()}};
}
void Backend::setUpdate(const QVariantMap &patch) { for (auto it = patch.begin(); it != patch.end(); ++it) m_update[it.key()] = it.value(); emit updateChanged(); }
void Backend::failUpdate(const QString &why) { setUpdate({{"state", "error"}, {"error", why}, {"busy", false}}); setStatus(why); emit installChanged(); }

static QList<int> versionParts(const QString &v) { QList<int> r; for (const QString &p : v.split('.')) r << p.toInt(); while (r.size() < 3) r << 0; return r; }
static bool versionNewer(const QString &a, const QString &b) { return versionParts(a) > versionParts(b); }
static bool isPackageDir(const QString &d) { return QFileInfo(d + "/bin/nekont-manager").exists() && QFileInfo(d + "/share/nekont/runtime/c").isDir(); }

// launchers in ~/.local/bin and the menu entry, pointing at dir
void Backend::finishInstall(const QString &dir) {
    const QString bin = QDir::homePath() + "/.local/bin";
    QDir().mkpath(bin);
    for (const char *n : {"nekont", "nekont-manager"}) {
        const QString link = bin + "/" + n, target = dir + "/" + n;
        const QFileInfo li(link);
        if (li.isSymLink() || !li.exists()) { QFile::remove(link); QFile::link(target, link); }   // a regular file of that name is the user's
    }
    const QString apps = QStandardPaths::writableLocation(QStandardPaths::ApplicationsLocation);
    QDir().mkpath(apps);
    QFile d(apps + "/nekont.desktop");
    if (d.open(QIODevice::WriteOnly | QIODevice::Truncate))
        d.write(QString("[Desktop Entry]\nType=Application\nName=nekoNT\nComment=Run Windows programs\nExec=%1/nekont-manager\nTerminal=false\nCategories=Utility;\n").arg(dir).toUtf8());
}

// the new folder is next to the install, so the swap is two renames; the old install stays as <install>.old until the next swap
static bool swapIn(const QString &fresh, const QString &root, QString *err) {
    const QString old = root + ".old";
    if (QFileInfo(old).exists()) QDir(old).removeRecursively();
    const bool had = QFileInfo(root).exists();
    if (had && !QDir().rename(root, old)) { *err = "could not move the current install aside"; return false; }
    if (!QDir().rename(fresh, root)) { if (had) QDir().rename(old, root); *err = "could not put the new install in place"; return false; }
    return true;
}
static void runAsync(QObject *parent, const QString &prog, const QStringList &args, std::function<void(int, const QString &)> done) {
    auto *p = new QProcess(parent);
    QObject::connect(p, &QProcess::finished, parent, [=](int code, QProcess::ExitStatus st) {
        const QString out = QString::fromLocal8Bit(p->readAllStandardOutput()) + QString::fromLocal8Bit(p->readAllStandardError());
        p->deleteLater(); done(st == QProcess::NormalExit ? code : -1, out); });
    QObject::connect(p, &QProcess::errorOccurred, parent, [=](QProcess::ProcessError e) { if (e == QProcess::FailedToStart) { const QString s = p->errorString(); p->deleteLater(); done(-1, s); } });
    p->start(prog, args);
}

void Backend::installHere() {
    if (m_busy) return;
    if (!m_procs.isEmpty()) { setStatus(tr("Close running apps first.")); return; }
    const QString src = packageRoot(), root = installRoot();
    if (!isPackageDir(src)) { setStatus(tr("This manager is not running from a nekoNT package (no bin/ and share/nekont/runtime next to it).")); return; }
    if (QFileInfo(root).canonicalFilePath() == src) { setStatus(tr("Already installed at %1.").arg(root)); return; }
    const QString fresh = root + ".new";
    QDir(fresh).removeRecursively(); QDir().mkpath(QFileInfo(root).absolutePath());
    m_busy = true; emit busyChanged(); setStatus(tr("Installing nekoNT to %1...").arg(root));
    runAsync(this, "cp", {"-a", "--reflink=auto", src, fresh}, [=](int code, const QString &out) {
        m_busy = false; emit busyChanged();
        QString err;
        if (code != 0) { QDir(fresh).removeRecursively(); setStatus(tr("Could not copy nekoNT: %1").arg(out.trimmed())); return; }
        if (!swapIn(fresh, root, &err)) { QDir(fresh).removeRecursively(); setStatus(tr("Install failed: %1.").arg(err)); return; }
        finishInstall(root); emit installChanged();
        setStatus(tr("Installed to %1. Start nekoNT from the menu or with the nekont command.").arg(root));
    });
}

static QNetworkRequest apiRequest(const QUrl &u) {
    QNetworkRequest r(u);
    r.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    r.setRawHeader("Accept", "application/vnd.github+json");
    r.setHeader(QNetworkRequest::UserAgentHeader, QString("nekont-manager/%1").arg(NEKONT_VERSION));
    return r;
}

void Backend::checkForUpdates() {
    if (m_update.value("state") == "checking" || m_update.value("busy").toBool()) return;
    const QString url = qEnvironmentVariable("NEKONT_RELEASES_URL", "https://api.github.com/repos/m0nnnna/NekoNT/releases?per_page=30");
    setUpdate({{"state", "checking"}, {"error", QString()}, {"busy", false}, {"progress", 0.0}});
    setStatus(tr("Checking for a newer nekoNT..."));
    QNetworkReply *r = m_net.get(apiRequest(QUrl(url)));
    connect(r, &QNetworkReply::finished, this, [=] {
        r->deleteLater();
        if (r->error() != QNetworkReply::NoError) { failUpdate(tr("Could not reach the release list: %1").arg(r->errorString())); return; }
        const QJsonDocument doc = QJsonDocument::fromJson(r->readAll());
        const QJsonArray rel = doc.isArray() ? doc.array() : QJsonArray{doc.object()};
        static const QRegularExpression pkg("^nekont-(\\d+\\.\\d+\\.\\d+)-linux-x86_64\\.tar\\.gz$");
        QVariantMap best;
        for (const QJsonValue &rv : rel) {
            const QJsonObject o = rv.toObject(); if (o["draft"].toBool()) continue;
            QString tarName, tarUrl, sumsUrl; qint64 size = 0;
            for (const QJsonValue &av : o["assets"].toArray()) {
                const QJsonObject a = av.toObject(); const QString n = a["name"].toString();
                if (pkg.match(n).hasMatch()) { tarName = n; tarUrl = a["browser_download_url"].toString(); size = a["size"].toVariant().toLongLong(); }
                else if (n == "SHA256SUMS") sumsUrl = a["browser_download_url"].toString();
            }
            if (tarName.isEmpty()) continue;
            const QString v = pkg.match(tarName).captured(1);
            if (!best.isEmpty() && !versionNewer(v, best["version"].toString())) continue;
            best = {{"version", v}, {"tarName", tarName}, {"tarUrl", tarUrl}, {"sumsUrl", sumsUrl}, {"size", size},
                    {"name", o["name"].toString()}, {"prerelease", o["prerelease"].toBool()}, {"notes", o["body"].toString().left(1200)}};
        }
        if (best.isEmpty()) { setUpdate({{"state", "none"}}); setStatus(tr("No nekoNT release with a Linux package has been published yet.")); return; }
        best["state"] = versionNewer(best["version"].toString(), NEKONT_VERSION) ? "available" : "uptodate";
        best["current"] = QString(NEKONT_VERSION);
        setUpdate(best);
        setStatus(best["state"] == "available" ? tr("nekoNT %1 is available.").arg(best["version"].toString()) : tr("nekoNT is up to date (%1).").arg(NEKONT_VERSION));
    });
}

static QString sha256File(const QString &path) {
    QFile f(path); if (!f.open(QIODevice::ReadOnly)) return QString();
    QCryptographicHash h(QCryptographicHash::Sha256); while (!f.atEnd()) h.addData(f.read(1 << 20));
    return QString::fromLatin1(h.result().toHex());
}

void Backend::installUpdate() {
    if (m_update.value("state") != "available" || m_update.value("busy").toBool()) return;
    if (!m_procs.isEmpty()) { setStatus(tr("Close running apps first.")); return; }
    const QString ver = m_update["version"].toString(), tarName = m_update["tarName"].toString(), tarUrl = m_update["tarUrl"].toString(), sumsUrl = m_update["sumsUrl"].toString();
    if (sumsUrl.isEmpty()) { failUpdate(tr("That release has no SHA256SUMS file, so the download cannot be checked. Not installing it.")); return; }
    const QString work = stateHome() + "/update";
    QDir(work).removeRecursively(); QDir().mkpath(work);
    setUpdate({{"busy", true}, {"progress", 0.0}, {"error", QString()}});
    setStatus(tr("Downloading nekoNT %1...").arg(ver));
    QNetworkReply *sums = m_net.get(apiRequest(QUrl(sumsUrl)));
    connect(sums, &QNetworkReply::finished, this, [=] {
        sums->deleteLater();
        if (sums->error() != QNetworkReply::NoError) { failUpdate(tr("Could not download SHA256SUMS: %1").arg(sums->errorString())); return; }
        QString want;
        for (const QString &l : QString::fromUtf8(sums->readAll()).split('\n')) {
            const QStringList f = l.simplified().split(' ');
            if (f.size() == 2 && QString(f[1]).remove('*') == tarName) want = f[0].toLower();
        }
        if (want.size() != 64) { failUpdate(tr("SHA256SUMS does not list %1. Not installing it.").arg(tarName)); return; }
        const QString tar = work + "/" + tarName;
        auto *file = new QFile(tar, this);
        if (!file->open(QIODevice::WriteOnly)) { failUpdate(tr("Cannot write %1").arg(tar)); return; }
        QNetworkReply *dl = m_net.get(apiRequest(QUrl(tarUrl)));
        connect(dl, &QNetworkReply::readyRead, this, [=] { file->write(dl->readAll()); });
        connect(dl, &QNetworkReply::downloadProgress, this, [=](qint64 got, qint64 total) { if (total > 0) setUpdate({{"progress", double(got) / double(total)}}); });
        connect(dl, &QNetworkReply::finished, this, [=] {
            dl->deleteLater(); file->write(dl->readAll()); file->close(); file->deleteLater();
            if (dl->error() != QNetworkReply::NoError) { failUpdate(tr("The download failed: %1").arg(dl->errorString())); return; }
            if (sha256File(tar) != want) { QFile::remove(tar); failUpdate(tr("The download does not match its SHA256 in SHA256SUMS. Not installing it.")); return; }
            setStatus(tr("Checking and unpacking nekoNT %1...").arg(ver));
            // only paths inside nekont-<version>/ are unpacked
            runAsync(this, "tar", {"-tzf", tar}, [=](int code, const QString &list) {
                const QString top = "nekont-" + ver + "/";
                bool ok = code == 0 && !list.trimmed().isEmpty();
                for (const QString &l : list.split('\n', Qt::SkipEmptyParts)) if (!l.startsWith(top) || l.contains("/../") || l.endsWith("/..")) { ok = false; break; }
                if (!ok) { failUpdate(tr("The package has an unexpected layout. Not installing it.")); return; }
                const QString root = installRoot(), parent = QFileInfo(root).absolutePath(), stage = parent + "/.nekont-update";
                QDir(stage).removeRecursively(); QDir().mkpath(stage);
                runAsync(this, "tar", {"-xzf", tar, "-C", stage, "--no-same-owner"}, [=](int code2, const QString &out) {
                    const QString got = stage + "/nekont-" + ver;
                    QString err;
                    if (code2 != 0 || !isPackageDir(got)) { QDir(stage).removeRecursively(); failUpdate(tr("Unpacking failed: %1").arg(out.trimmed())); return; }
                    const QString fresh = root + ".new"; QDir(fresh).removeRecursively();
                    if (!QDir().rename(got, fresh) || !swapIn(fresh, root, &err)) { QDir(stage).removeRecursively(); QDir(fresh).removeRecursively(); failUpdate(tr("Install failed: %1.").arg(err.isEmpty() ? "could not move the package" : err)); return; }
                    QDir(stage).removeRecursively(); QDir(work).removeRecursively();
                    finishInstall(root);
                    setUpdate({{"busy", false}, {"state", "installed"}, {"progress", 1.0}});
                    emit installChanged();
                    setStatus(tr("nekoNT %1 is installed. Restart the manager to use it. Your programs and settings are unchanged; the previous version is kept for roll back.").arg(ver));
                });
            });
        });
    });
}

void Backend::rollbackUpdate() {
    const QString root = installRoot(), old = root + ".old", tmp = root + ".rolled";
    if (!QFileInfo(old).isDir()) { setStatus(tr("There is no previous install to go back to.")); return; }
    if (!m_procs.isEmpty()) { setStatus(tr("Close running apps first.")); return; }
    QDir(tmp).removeRecursively();
    if (QFileInfo(root).exists() && !QDir().rename(root, tmp)) { setStatus(tr("Could not move the current install aside.")); return; }
    if (!QDir().rename(old, root)) { if (QFileInfo(tmp).exists()) QDir().rename(tmp, root); setStatus(tr("Could not restore the previous install.")); return; }
    if (QFileInfo(tmp).exists()) QDir().rename(tmp, old);   // the version rolled back from becomes the kept one: rolling back twice returns to it
    finishInstall(root); emit installChanged();
    setStatus(tr("Went back to the previous nekoNT. Restart the manager."));
}
