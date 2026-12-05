// Shared by test_launcher and test_gui: temporary .app bundles that leave
// Launch Services again. Opening a bundle through the system registers it
// with Launch Services, and a registration can outlive the folder it pointed
// to; TempAppBundle unregisters its bundle before the QTemporaryDir that holds
// it (declared earlier, so destroyed later) deletes the folder.
#pragma once

#include <QDir>
#include <QFileInfo>
#include <QProcess>
#include <QString>
#include <utility>

inline const char* const kLsregister =
    "/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister";

// Owns the path of one temporary bundle; its destructor runs `lsregister -u`
// on it, with a short time limit. Empty when the bundle could not be built.
class TempAppBundle {
public:
    TempAppBundle() = default;
    explicit TempAppBundle(QString path) : path_(std::move(path)) {}
    ~TempAppBundle() { unregister(); }
    TempAppBundle(const TempAppBundle&) = delete;
    TempAppBundle& operator=(const TempAppBundle&) = delete;
    TempAppBundle(TempAppBundle&& other) noexcept : path_(std::exchange(other.path_, QString())) {}
    TempAppBundle& operator=(TempAppBundle&& other) noexcept {
        if (this != &other) {
            unregister();
            path_ = std::exchange(other.path_, QString());
        }
        return *this;
    }

    const QString& path() const { return path_; }
    bool isEmpty() const { return path_.isEmpty(); }

private:
    void unregister() {
        if (path_.isEmpty()) return;
        QProcess lsregister;
        lsregister.start(QString::fromLatin1(kLsregister), {QStringLiteral("-u"), path_});
        if (lsregister.waitForStarted(2000) && !lsregister.waitForFinished(5000)) {
            lsregister.kill();
            lsregister.waitForFinished(1000);
        }
        path_.clear();
    }

    QString path_;
};

// Empty when the temporary folder is fine; otherwise why the tests must not run.
// Bundles built under the home folder are found by Spotlight and Launch
// Services and can show up as applications (the 1.3 phantom icon).
// The rule on two canonical paths; the overload below applies it to this process.
inline QString temporaryFolderProblem(const QString& temp, const QString& home) {
    if (temp.isEmpty() || home.isEmpty()) return {};
    if (temp != home && !temp.startsWith(home + QLatin1Char('/'))) return {};
    return QStringLiteral("The temporary folder (%1) is inside the home folder. These tests build .app bundles in it, which "
                          "macOS could then list as applications. Run them with TMPDIR unset, or pointing to a folder "
                          "outside the home folder (the default is under /var/folders).")
        .arg(temp);
}

inline QString temporaryFolderProblem() {
    return temporaryFolderProblem(QFileInfo(QDir::tempPath()).canonicalFilePath(), QFileInfo(QDir::homePath()).canonicalFilePath());
}
