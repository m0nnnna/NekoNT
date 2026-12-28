#pragma once
#include <QObject>
#include <QVariantList>
#include <QVariantMap>
#include <QProcess>
#include <QHash>
#include <QSet>
#include <QNetworkAccessManager>

// Everything the QML UI needs: app library, launching, installing, diagnostics.
class Backend : public QObject {
    Q_OBJECT
    Q_PROPERTY(QVariantList apps READ apps NOTIFY appsChanged)
    Q_PROPERTY(QVariantList catalog READ catalog CONSTANT)
    Q_PROPERTY(QVariantMap settings READ settings NOTIFY settingsChanged)
    Q_PROPERTY(QString status READ status NOTIFY statusChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(bool runtimeReady READ runtimeReady NOTIFY appsChanged)
    Q_PROPERTY(QVariantMap install READ install NOTIFY installChanged)     // where nekoNT is installed and what is running
    Q_PROPERTY(QVariantMap update READ update NOTIFY updateChanged)        // the latest release found, and the progress of getting it
public:
    explicit Backend(QObject *parent = nullptr);
    QVariantList apps() const { return m_apps; }
    QVariantList catalog() const { return m_catalog; }
    QVariantMap settings() const { return m_settings; }
    QString status() const { return m_status; }
    bool busy() const { return m_busy; }
    bool runtimeReady() const;
    QVariantMap install() const;
    QVariantMap update() const { return m_update; }

    // library
    Q_INVOKABLE void addPortable(const QString &exePath, const QString &name);   // run an .exe from a host folder (mapped as D:)
    Q_INVOKABLE void installExe(const QString &setupPath);                        // run an installer into the prefix, then offer new .exe files
    Q_INVOKABLE void addInstalled(const QString &ntPath, const QString &name);   // register an .exe already inside C:
    Q_INVOKABLE QStringList newExecutables() const { return m_newExes; }
    Q_INVOKABLE void removeApp(const QString &id);
    Q_INVOKABLE void setAppOption(const QString &id, const QString &key, const QVariant &v);
    Q_INVOKABLE void launch(const QString &id);
    Q_INVOKABLE void stop(const QString &id);
    Q_INVOKABLE void launchVerbose(const QString &id);   // once, with verbose logging: what the "this didn't work" dialog offers
    Q_INVOKABLE int killAll();                           // SIGKILL every nekoNT process of this user, whoever started it; returns how many
    Q_INVOKABLE int nekontProcessCount() const;
    Q_INVOKABLE bool dxvkAvailable() const;
    Q_INVOKABLE bool directAvailable() const;            // ntlayer-direct is installed beside ntlayer
    Q_INVOKABLE void copyText(const QString &t) const;
    Q_INVOKABLE bool isRunning(const QString &id) const { return m_procs.contains(id); }
    Q_INVOKABLE QString logTail(const QString &id, int lines = 200) const;
    Q_INVOKABLE void openLogs() const;
    Q_INVOKABLE void openDrives() const;   // the prefix's dosdevices folder (drive letter symlinks)
    // installing and updating nekoNT itself (the release package this manager came in; ~/.local/opt/nekont)
    Q_INVOKABLE void installHere();          // copy the package this manager runs from into the install folder, with the launchers and menu entry
    Q_INVOKABLE void checkForUpdates();      // ask GitHub's releases for a newer package (only when asked)
    Q_INVOKABLE void installUpdate();        // download it, check its SHA256, unpack it beside the install and swap; the old one is kept
    Q_INVOKABLE void rollbackUpdate();       // swap the kept old install back
    // settings / diagnostics
    Q_INVOKABLE void setSetting(const QString &key, const QVariant &v);
    Q_INVOKABLE QVariantList runChecks() const;
    Q_INVOKABLE void exportReport();
    Q_INVOKABLE void resetPrefix();
    Q_INVOKABLE QString localPath(const QString &fileUrl) const;
    Q_INVOKABLE QVariantList mountedDrives() const;   // mounted disks and network shares (name + folder URL) for the file picker

signals:
    void appsChanged();
    void settingsChanged();
    void statusChanged();
    void busyChanged();
    void installFinished(const QStringList &newExes);
    void reportReady(const QString &path);
    void installChanged();
    void updateChanged();
    void appExited(const QString &id, int code);
    // an app (or installer) died instead of closing: exit code, whether it crashed, seconds it ran, and the lines of its log worth reading
    void appFailed(const QString &id, const QString &name, int code, bool crashed, int seconds, const QString &details);

private:
    QString binDir() const;       // ntlayer, ntview-wl, ntgpu
    QString runtimeDir() const;   // pristine sysroot shipped with the release
    QString prefixDir() const;    // per-user sysroot (C: lives in prefix/c)
    QString logDir() const;
    bool ensurePrefix();
    void topUpPrefix();      // copy runtime/provisioned.txt files missing from an existing prefix
    QProcessEnvironment buildEnv(const QVariantMap &app) const;
    void runNt(const QString &id, const QString &ntExe, const QString &args, const QVariantMap &app, bool installer);
    QSet<QString> scanExes() const;
    int scanShortcuts();          // add apps for new Start Menu / Desktop shortcuts in the prefix; returns how many were added
    void load(); void save();
    void setStatus(const QString &s);
    QVariantMap *find(const QString &id);

    QVariantList m_apps, m_catalog;
    QVariantMap m_settings;
    QString m_status; bool m_busy = false;
    QHash<QString, QProcess *> m_procs;
    QHash<QString, qint64> m_startedMs;   // when each running app started (ms since epoch)
    QSet<QString> m_stopped;              // apps the user stopped or killed: their exit is not a failure
    QString failureDetails(const QString &id) const;
    QString installRoot() const;     // NEKONT_INSTALL_DIR, else ~/.local/opt/nekont
    QString packageRoot() const;     // the folder with bin/ and share/ that this manager runs from
    void setUpdate(const QVariantMap &patch);
    void failUpdate(const QString &why);
    void finishInstall(const QString &fromDir);   // launchers and menu entry for the install folder
    QNetworkAccessManager m_net;
    QVariantMap m_update;
    QSet<QString> m_before; QStringList m_newExes;
    QStringList m_dismissed;      // lower-cased exe paths of auto-added apps the user removed (not re-added)
    class QTimer *m_scanTimer = nullptr;
};
