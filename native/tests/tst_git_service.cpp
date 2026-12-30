#include "relay/git_service.hpp"
#include "relay/process_runner.hpp"

#include <QByteArray>
#include <QColor>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFuture>
#include <QImage>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QSet>
#include <QTemporaryDir>
#include <QTest>
#include <QThreadPool>
#include <QtConcurrentRun>

#include <algorithm>
#include <limits>

namespace {

void writeFile(const QString& path, const QByteArray& contents) {
  QFile file(path);
  QVERIFY2(file.open(QIODevice::WriteOnly | QIODevice::Truncate),
           qPrintable(QStringLiteral("Could not write %1: %2").arg(path, file.errorString())));
  QCOMPARE(file.write(contents), contents.size());
}

QProcessEnvironment gitIdentity() {
  auto environment = QProcessEnvironment::systemEnvironment();
  environment.insert(QStringLiteral("GIT_AUTHOR_NAME"), QStringLiteral("Ada Lovelace"));
  environment.insert(QStringLiteral("GIT_AUTHOR_EMAIL"), QStringLiteral("ada@example.com"));
  environment.insert(QStringLiteral("GIT_COMMITTER_NAME"), QStringLiteral("Grace Hopper"));
  environment.insert(QStringLiteral("GIT_COMMITTER_EMAIL"), QStringLiteral("grace@example.com"));
  return environment;
}

QString runGit(const QString& workingDirectory, QStringList arguments,
               const QProcessEnvironment& environment = gitIdentity()) {
  arguments.prepend(workingDirectory);
  arguments.prepend(QStringLiteral("-C"));
  relay::ProcessRequest request{QStringLiteral("git"), arguments};
  request.environment = environment;
  return QString::fromUtf8(relay::ProcessRunner::run(request).standardOutput).trimmed();
}

void initRepository(const QString& root) {
  runGit(root, {QStringLiteral("init"), QStringLiteral("-q"), QStringLiteral("-b"),
                QStringLiteral("main"), QStringLiteral(".")});
}

void commitAll(const QString& root, const QString& message) {
  runGit(root, {QStringLiteral("add"), QStringLiteral(".")});
  runGit(root, {QStringLiteral("commit"), QStringLiteral("-q"), QStringLiteral("-m"), message});
}

void populateHistoryFixture(const QString& root) {
  initRepository(root);
  writeFile(QDir(root).filePath(QStringLiteral("root.txt")), QByteArrayLiteral("root\n"));
  runGit(root, {QStringLiteral("add"), QStringLiteral(".")});
  runGit(root, {QStringLiteral("commit"), QStringLiteral("-q"), QStringLiteral("-m"),
                QStringLiteral("Root commit"), QStringLiteral("-m"),
                QStringLiteral("Body of the root commit.")});

  writeFile(QDir(root).filePath(QStringLiteral("gone.txt")), QByteArrayLiteral("temporary\n"));
  commitAll(root, QStringLiteral("Add a file that will be removed"));
  runGit(root, {QStringLiteral("checkout"), QStringLiteral("-q"), QStringLiteral("-b"),
                QStringLiteral("side")});
  writeFile(QDir(root).filePath(QStringLiteral("side.txt")), QByteArrayLiteral("side\n"));
  commitAll(root, QStringLiteral("Side branch work"));
  runGit(root, {QStringLiteral("checkout"), QStringLiteral("-q"), QStringLiteral("main")});
  writeFile(QDir(root).filePath(QStringLiteral("main.txt")), QByteArrayLiteral("main\n"));
  commitAll(root, QStringLiteral("Main only change"));
  runGit(root, {QStringLiteral("merge"), QStringLiteral("-q"), QStringLiteral("--no-ff"),
                QStringLiteral("side"), QStringLiteral("-m"),
                QStringLiteral("Merge side into main")});
  runGit(root, {QStringLiteral("tag"), QStringLiteral("v1.0.0")});
  runGit(root, {QStringLiteral("rm"), QStringLiteral("-q"), QStringLiteral("gone.txt")});
  runGit(root, {QStringLiteral("commit"), QStringLiteral("-q"), QStringLiteral("-m"),
                QStringLiteral("Remove the temporary file")});
}

const relay::HistoryCommit& commitNamed(const QList<relay::HistoryCommit>& commits,
                                        const QString& title) {
  const auto iterator = std::find_if(commits.cbegin(), commits.cend(),
                                     [&title](const auto& commit) {
                                       return commit.title == title;
                                     });
  if (iterator == commits.cend()) qFatal("Expected history commit was not found");
  return *iterator;
}

const relay::ChangedFile& fileNamed(const QList<relay::ChangedFile>& files,
                                    const QString& path) {
  const auto iterator =
      std::find_if(files.cbegin(), files.cend(), [&path](const auto& file) {
        return file.path == path;
      });
  if (iterator == files.cend()) qFatal("Expected changed file was not found");
  return *iterator;
}

QStringList hashesOf(const QList<relay::HistoryCommit>& commits) {
  QStringList hashes;
  for (const auto& commit : commits) hashes.append(commit.fullHash);
  return hashes;
}

// Input for fast-import, where one Git process creates thousands of commits.
// They have no files and are all on main; the last one becomes its tip.
struct CommitStream {
  // Returns the commit's number, by which later commits name it as a parent.
  int add(const qint64 committed, const QList<int>& parents = {}, QByteArray message = {}, const QByteArray& author = {}) {
    ++count;
    if (message.isEmpty()) message = "commit " + QByteArray::number(count);
    text += "commit refs/heads/main\nmark :" + QByteArray::number(count) + "\n";
    if (!author.isEmpty()) text += "author " + author + "\n";
    text += "committer Fixture <fixture@example.test> " + QByteArray::number(committed) + " +0000\ndata " +
            QByteArray::number(message.size()) + "\n" + message + "\n";
    if (count == 1 && !base.isEmpty()) text += "from " + base + "\n";
    for (qsizetype index = 0; index < parents.size(); ++index)
      text += QByteArray(index == 0 ? "from :" : "merge :") + QByteArray::number(parents.at(index)) + "\n";
    text += "\n";
    return count;
  }

  QByteArray base;  // existing commit the first one continues from, if any
  QByteArray text;
  int count{};
};

void importCommits(const QString& root, const QByteArray& stream) {
  relay::ProcessRequest request{QStringLiteral("git"), {QStringLiteral("-C"), root, QStringLiteral("fast-import"), QStringLiteral("--quiet")}};
  request.standardInput = stream;
  static_cast<void>(relay::ProcessRunner::run(request));
}

// Reads a branch's whole history page by page in date order, as scrolling does.
QStringList pagedHashes(const relay::GitService& service, const QString& root, const int pageSize) {
  auto page = service.readHistoryPage(root, 0, pageSize, {}, false, {}, false);
  auto hashes = hashesOf(page.commits);
  while (!page.endOfHistory && !page.commits.isEmpty()) {
    page = service.readHistoryPage(root, static_cast<int>(hashes.size()), pageSize, page.anchor, false, {}, false);
    hashes.append(hashesOf(page.commits));
  }
  return hashes;
}

constexpr qint64 importStart = 1700000000;

}  // namespace

class GitServiceTest final : public QObject {
  Q_OBJECT

 private slots:
  void previewsImageBeforeAndAfterWithoutTextConversion() {
    QTemporaryDir root;
    initRepository(root.path());
    QImage before(8, 8, QImage::Format_ARGB32);
    before.fill(Qt::red);
    QVERIFY(before.save(root.path() + QStringLiteral("/image.png")));
    commitAll(root.path(), QStringLiteral("red"));
    const auto hash = runGit(root.path(), {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    QImage after(10, 6, QImage::Format_ARGB32);
    after.fill(Qt::blue);
    QVERIFY(after.save(root.path() + QStringLiteral("/image.png")));
    relay::GitService service;
    const auto preview = service.readFilePreview(root.path(), QStringLiteral("image.png"));
    QCOMPARE(preview.before.size(), QSize(8, 8));
    QCOMPARE(preview.after.size(), QSize(10, 6));
    QCOMPARE(preview.before.pixelColor(0, 0), QColor(Qt::red));
    QCOMPARE(preview.after.pixelColor(0, 0), QColor(Qt::blue));
    const auto historical = service.readFilePreview(root.path(), QStringLiteral("image.png"), hash);
    QVERIFY(historical.before.isNull());
    QCOMPARE(historical.after.pixelColor(0, 0), QColor(Qt::red));
    writeFile(root.path() + QStringLiteral("/image.png"), QByteArrayLiteral("not an image\n"));
    const auto unavailable = service.readFilePreview(root.path(), QStringLiteral("image.png"));
    QVERIFY(unavailable.before.isNull());
    QVERIFY(unavailable.after.isNull());
    QVERIFY(unavailable.diff.startsWith(QStringLiteral("Image preview unavailable")));
  }

  void untrackedSymlinkNeverPreviewsTargetContents() {
#ifndef Q_OS_WIN
    QTemporaryDir root;
    QTemporaryDir outside;
    initRepository(root.path());
    writeFile(outside.path() + QStringLiteral("/private.txt"), QByteArrayLiteral("PRIVATE TARGET CONTENT\n"));
    QVERIFY(QFile::link(outside.path() + QStringLiteral("/private.txt"), root.path() + QStringLiteral("/link")));
    relay::GitService service;
    const auto state = service.readRepository(root.path());
    QCOMPARE(state.files.size(), 1);
    const auto preview = service.getFileDiff(root.path(), QStringLiteral("link"));
    QVERIFY(preview.startsWith(QStringLiteral("Symbolic link")));
    QVERIFY(!preview.contains(QStringLiteral("PRIVATE TARGET CONTENT")));
#endif
  }

  void previewsPreserveTrailingSpacesAndDoNotInventAnExtraLine() {
    QTemporaryDir root;
    initRepository(root.path());
    const auto file = root.filePath(QStringLiteral("text.txt"));
    writeFile(file, QByteArrayLiteral("before\n"));
    commitAll(root.path(), QStringLiteral("Initial"));
    writeFile(file, QByteArrayLiteral("after   \n"));
    relay::GitService service;
    QVERIFY(service.getFileDiff(root.path(), QStringLiteral("text.txt")).endsWith(QStringLiteral("+after   \n")));
    writeFile(root.filePath(QStringLiteral("new.txt")), QByteArrayLiteral("one\n"));
    const auto diff = service.getFileDiff(root.path(), QStringLiteral("new.txt"));
    QVERIFY(diff.contains(QStringLiteral("@@ -0,0 +1,1 @@")));
    QVERIFY(!diff.endsWith(QStringLiteral("\n+")));
  }

  void resolvesThePushUrlIndependentlyOfTheFetchUrl() {
    QTemporaryDir root;
    initRepository(root.path());
    runGit(root.path(), {QStringLiteral("remote"), QStringLiteral("add"), QStringLiteral("origin"),
                        QStringLiteral("https://example.test/team/repo.git")});
    runGit(root.path(), {QStringLiteral("remote"), QStringLiteral("set-url"), QStringLiteral("--push"),
                        QStringLiteral("origin"), QStringLiteral("https://github.com/team/repo.git")});
    relay::GitService service;
    QCOMPARE(service.originRemoteUrl(root.path()), QStringLiteral("https://example.test/team/repo.git"));
    QCOMPARE(service.originRemoteUrl(root.path(), true), QStringLiteral("https://github.com/team/repo.git"));
    runGit(root.path(), {QStringLiteral("remote"), QStringLiteral("set-url"), QStringLiteral("--add"),
                        QStringLiteral("--push"), QStringLiteral("origin"), QStringLiteral("https://example.test/other.git")});
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, static_cast<void>(service.originRemoteUrl(root.path(), true)));
  }

  void credentialHelperScopesSecretsToGithubAndTreatsHandlesAsData() {
    QTemporaryDir root;
    const auto ask = [&](const QByteArray& input) {
      QProcess process;
      auto environment = QProcessEnvironment::systemEnvironment();
      environment.insert(QStringLiteral("GIT_TERMINAL_PROMPT"), QStringLiteral("0"));
      environment.insert(QStringLiteral("GIT_CONFIG_NOSYSTEM"), QStringLiteral("1"));
      environment.insert(QStringLiteral("GIT_CONFIG_GLOBAL"), root.filePath(QStringLiteral("no-config")));
      environment.insert(QStringLiteral("GIT_ASKPASS"), QString{});
      environment.insert(QStringLiteral("RELAY_GIT_TOKEN"), QStringLiteral("test-token"));
      environment.insert(QStringLiteral("RELAY_GIT_USERNAME"), QStringLiteral("$(echo injected)"));
      process.setProcessEnvironment(environment);
      process.start(QStringLiteral("git"), {QStringLiteral("-c"), QStringLiteral("credential.helper="),
          QStringLiteral("-c"), QStringLiteral("credential.helper=") + relay::GitService::githubCredentialHelper(),
          QStringLiteral("credential"), QStringLiteral("fill")});
      if (!process.waitForStarted(5000)) return QByteArray{};
      process.write(input);
      process.closeWriteChannel();
      if (!process.waitForFinished(5000)) { process.kill(); process.waitForFinished(); return QByteArray{}; }
      return process.readAllStandardOutput();
    };
    const auto github = ask(QByteArrayLiteral("protocol=https\nhost=github.com\n\n"));
    QVERIFY(github.contains("password=test-token"));
    QVERIFY(github.contains("username=$(echo injected)"));
    QVERIFY(!ask(QByteArrayLiteral("protocol=https\nhost=example.test\n\n")).contains("test-token"));
    QVERIFY(!ask(QByteArrayLiteral("protocol=http\nhost=github.com\n\n")).contains("test-token"));
    // Git passes the host in the URL's own case.
    QVERIFY(ask(QByteArrayLiteral("protocol=https\nhost=GitHub.com\n\n")).contains("password=test-token"));
    QVERIFY(!ask(QByteArrayLiteral("protocol=https\nhost=github.com.example.test\n\n")).contains("test-token"));
    QVERIFY(!ask(QByteArrayLiteral("protocol=https\nhost=notgithub.com\n\n")).contains("test-token"));
  }

  void fetchesAllOriginBranchesFromSingleBranchClone() {
    QTemporaryDir root;
    const auto seed = root.filePath(QStringLiteral("seed"));
    const auto clone = root.filePath(QStringLiteral("clone"));
    QVERIFY(QDir().mkpath(seed));
    initRepository(seed);
    writeFile(seed + QStringLiteral("/a.txt"), QByteArrayLiteral("main\n"));
    commitAll(seed, QStringLiteral("Initial"));
    runGit(seed, {QStringLiteral("branch"), QStringLiteral("remote-only")});
    runGit(root.path(), {QStringLiteral("clone"), QStringLiteral("--single-branch"), QStringLiteral("--branch"), QStringLiteral("main"), seed, clone});
    const auto refspec = runGit(clone, {QStringLiteral("config"), QStringLiteral("--get-all"), QStringLiteral("remote.origin.fetch")});
    relay::GitService service;
    QVERIFY(!service.readRepository(clone).remoteBranches.contains(QStringLiteral("origin/remote-only")));
    service.fetchOrigin(clone, {}, {}, {}, true);
    QVERIFY(service.readRepository(clone).remoteBranches.contains(QStringLiteral("origin/remote-only")));
    QCOMPARE(runGit(clone, {QStringLiteral("config"), QStringLiteral("--get-all"), QStringLiteral("remote.origin.fetch")}), refspec);
    QCOMPARE(service.readRepository(clone).branch, QStringLiteral("main"));
    runGit(seed, {QStringLiteral("branch"), QStringLiteral("-D"), QStringLiteral("remote-only")});
    runGit(clone, {QStringLiteral("config"), QStringLiteral("fetch.prune"), QStringLiteral("true")});
    service.fetchOrigin(clone, {}, {}, {}, true);
    QVERIFY(service.readRepository(clone).remoteBranches.contains(QStringLiteral("origin/remote-only")));
  }

  void browsesRemoteHistoryAndCreatesFromItWithoutChangingHead() {
    QTemporaryDir root;
    initRepository(root.path());
    writeFile(root.filePath(QStringLiteral("a.txt")), QByteArrayLiteral("main\n"));
    commitAll(root.path(), QStringLiteral("Initial"));
    const auto original = runGit(root.path(), {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    runGit(root.path(), {QStringLiteral("switch"), QStringLiteral("-c"), QStringLiteral("remote-only")});
    writeFile(root.filePath(QStringLiteral("a.txt")), QByteArrayLiteral("remote\n"));
    commitAll(root.path(), QStringLiteral("Remote work"));
    const auto remote = runGit(root.path(), {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    runGit(root.path(), {QStringLiteral("update-ref"), QStringLiteral("refs/remotes/gitea/remote-only"), remote});
    runGit(root.path(), {QStringLiteral("switch"), QStringLiteral("main")});
    runGit(root.path(), {QStringLiteral("branch"), QStringLiteral("-D"), QStringLiteral("remote-only")});
    relay::GitService service;
    const auto repository = service.readRepository(root.path());
    QVERIFY(repository.remoteBranches.contains(QStringLiteral("gitea/remote-only")));
    const auto page = service.readHistoryPage(root.path(), 0, 1, {}, false, QStringLiteral("refs/remotes/gitea/remote-only"));
    QCOMPARE(page.commits.first().fullHash, remote);
    const auto next = service.readHistoryPage(root.path(), 1, 1, page.anchor, false, QStringLiteral("refs/remotes/gitea/remote-only"));
    QCOMPARE(next.commits.first().fullHash, original);
    QCOMPARE(runGit(root.path(), {QStringLiteral("rev-parse"), QStringLiteral("HEAD")}), original);
    QCOMPARE(service.readHistoryPage(root.path()).commits.size(), 1);
    QCOMPARE(service.readHistoryPage(root.path(), 0, 50, {}, true).commits.size(), 2);
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, static_cast<void>(service.readHistoryPage(root.path(), 0, 50, {}, false, QStringLiteral("--all"))));
    service.createBranch(root.path(), QStringLiteral("review"), QStringLiteral("refs/remotes/gitea/remote-only"));
    QCOMPARE(runGit(root.path(), {QStringLiteral("rev-parse"), QStringLiteral("HEAD")}), remote);
    QCOMPARE(service.readRepository(root.path()).branch, QStringLiteral("review"));
  }

  void createsBranchesAndRejectsOptionLikeNames() {
    QTemporaryDir root;
    initRepository(root.path());
    writeFile(root.filePath(QStringLiteral("a.txt")), QByteArrayLiteral("a\n"));
    commitAll(root.path(), QStringLiteral("Initial"));
    relay::GitService service;
    service.createBranch(root.path(), QStringLiteral("feature/test"));
    QCOMPARE(service.readRepository(root.path()).branch, QStringLiteral("feature/test"));
    service.switchBranch(root.path(), QStringLiteral("main"));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, static_cast<void>(service.createBranch(root.path(), QStringLiteral("--force"))));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, static_cast<void>(service.switchBranch(root.path(), QStringLiteral("--detach"))));
    QCOMPARE(service.readRepository(root.path()).branch, QStringLiteral("main"));
  }

  void failedCloneReportsTheErrorWithoutProgress() {
    QTemporaryDir root;
    relay::GitService service;
    try {
      static_cast<void>(service.cloneRepository(root.filePath(QStringLiteral("missing")),
                                                root.filePath(QStringLiteral("clone"))));
      QFAIL("Cloning a missing repository succeeded.");
    } catch (const relay::ProcessError& error) {
      QVERIFY2(!error.qMessage().contains(QStringLiteral("Cloning into")), qPrintable(error.qMessage()));
      QVERIFY2(!error.qMessage().startsWith(QStringLiteral("fatal")), qPrintable(error.qMessage()));
      // Git words this differently per platform; it always names the source.
      QVERIFY2(error.qMessage().contains(QStringLiteral("missing")), qPrintable(error.qMessage()));
    }
  }

  void pullsFastForwardAndPreservesDivergentCommits() {
    QTemporaryDir root;
    const auto upstream = root.filePath(QStringLiteral("upstream"));
    const auto local = root.filePath(QStringLiteral("local"));
    QVERIFY(QDir().mkpath(upstream));
    initRepository(upstream);
    writeFile(QDir(upstream).filePath(QStringLiteral("first.txt")), QByteArrayLiteral("first\n"));
    commitAll(upstream, QStringLiteral("Initial"));
    relay::GitService service;
    static_cast<void>(service.cloneRepository(upstream, local));
    writeFile(QDir(upstream).filePath(QStringLiteral("second.txt")), QByteArrayLiteral("second\n"));
    commitAll(upstream, QStringLiteral("Second"));
    QVERIFY(service.pullOrigin(local).isEmpty());
    QCOMPARE(runGit(local, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")}),
             runGit(upstream, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")}));
    writeFile(QDir(local).filePath(QStringLiteral("local.txt")), QByteArrayLiteral("local\n"));
    commitAll(local, QStringLiteral("Local"));
    const auto head = runGit(local, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    writeFile(QDir(upstream).filePath(QStringLiteral("remote.txt")), QByteArrayLiteral("remote\n"));
    commitAll(upstream, QStringLiteral("Remote"));
    QCOMPARE(service.pullOrigin(local), QStringLiteral("refs/remotes/origin/main"));
    QCOMPARE(runGit(local, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")}), head);
    QVERIFY(QFileInfo::exists(QDir(local).filePath(QStringLiteral("local.txt"))));
    // Up to date with local commits ahead: nothing to pull, nothing diverged.
    runGit(local, {QStringLiteral("reset"), QStringLiteral("--hard"), QStringLiteral("origin/main")});
    writeFile(QDir(local).filePath(QStringLiteral("ahead.txt")), QByteArrayLiteral("ahead\n"));
    commitAll(local, QStringLiteral("Ahead"));
    const auto ahead = runGit(local, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    QVERIFY(service.pullOrigin(local).isEmpty());
    QCOMPARE(runGit(local, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")}), ahead);
  }

  void resolvesBundledRuntimeAndEnvironment() {
    QTemporaryDir resources;
    QTemporaryDir source;
    QVERIFY(resources.isValid());
    QVERIFY(source.isValid());
#ifdef Q_OS_WIN
    const auto relativeExecutable = QStringLiteral("git/cmd/git.exe");
    const auto expectedExecPath = QStringLiteral("git/mingw64/libexec/git-core");
#else
    const auto relativeExecutable = QStringLiteral("git/bin/git");
    const auto expectedExecPath = QStringLiteral("git/libexec/git-core");
#endif
    const auto executable = QDir(resources.path()).filePath(relativeExecutable);
    QVERIFY(QDir().mkpath(QFileInfo(executable).absolutePath()));
    writeFile(executable, QByteArrayLiteral("fixture"));

    const relay::GitService service(resources.path(), source.path());
    QCOMPARE(service.gitExecutable(), executable);
    const auto environment = service.gitProcessEnvironment();
    QCOMPARE(environment.value(QStringLiteral("GIT_EXEC_PATH")),
             QDir(resources.path()).filePath(expectedExecPath));
    QCOMPARE(environment.value(QStringLiteral("GIT_CONFIG_SYSTEM")),
             QDir(resources.path()).filePath(QStringLiteral("git/etc/gitconfig")));
    QVERIFY(environment.value(QStringLiteral("PATH")).startsWith(
        QDir(resources.path()).filePath(QStringLiteral("git"))));
  }

  void parsesStatusMatrixAndUntrackedCounts() {
    QTemporaryDir root;
    QVERIFY(root.isValid());
    writeFile(QDir(root.path()).filePath(QStringLiteral("plain.txt")),
              QByteArrayLiteral("one\ntwo\n"));
    writeFile(QDir(root.path()).filePath(QStringLiteral("binary.dat")),
              QByteArray("a\0b", 3));

    const auto files = relay::GitService::parseStatus(
        QStringLiteral("R  renamed.txt\0old.txt\0 D deleted.txt\0?? plain.txt\0?? binary.dat\0"),
        QStringLiteral("3\t2\trenamed.txt\0" "0\t4\tdeleted.txt\0"), root.path());
    QCOMPARE(files.size(), 4);

    const auto& renamed = fileNamed(files, QStringLiteral("renamed.txt"));
    QVERIFY(renamed.status == relay::FileStatus::modified);
    QCOMPARE(renamed.added, 3);
    QCOMPARE(renamed.removed, 2);

    const auto& deleted = fileNamed(files, QStringLiteral("deleted.txt"));
    QVERIFY(deleted.status == relay::FileStatus::deleted);
    QCOMPARE(deleted.removed, 4);

    const auto& plain = fileNamed(files, QStringLiteral("plain.txt"));
    QVERIFY(plain.status == relay::FileStatus::added);
    // A terminating newline is not an additional line of content.
    QCOMPARE(plain.added, 2);
    QCOMPARE(fileNamed(files, QStringLiteral("binary.dat")).added, 0);
  }

  void readsDiffsAndCommitsOnlySelectedFiles() {
    QTemporaryDir root;
    QVERIFY(root.isValid());
    initRepository(root.path());
    writeFile(QDir(root.path()).filePath(QStringLiteral("selected.txt")),
              QByteArrayLiteral("selected v1\n"));
    writeFile(QDir(root.path()).filePath(QStringLiteral("other.txt")),
              QByteArrayLiteral("other v1\n"));
    commitAll(root.path(), QStringLiteral("Initial"));

    writeFile(QDir(root.path()).filePath(QStringLiteral("selected.txt")),
              QByteArrayLiteral("selected v1\nselected v2\n"));
    writeFile(QDir(root.path()).filePath(QStringLiteral("other.txt")),
              QByteArrayLiteral("other v1\nother v2\n"));
    writeFile(QDir(root.path()).filePath(QStringLiteral("new.txt")),
              QByteArrayLiteral("new\n"));
    writeFile(QDir(root.path()).filePath(QStringLiteral("binary.dat")),
              QByteArray("x\0y", 3));

    const relay::GitService service;
    const auto repository = service.readRepository(root.path());
    QCOMPARE(repository.branch, QStringLiteral("main"));
    QCOMPARE(repository.files.size(), 4);
    QVERIFY(repository.latestCommit.has_value());
    QVERIFY(repository.firstCommit.has_value());
    QVERIFY(service.getFileDiff(root.path(), QStringLiteral("selected.txt"))
                .contains(QStringLiteral("+selected v2")));
    QVERIFY(service.getFileDiff(root.path(), QStringLiteral("new.txt"))
                .startsWith(QStringLiteral("--- /dev/null\n+++ b/new.txt")));
    QCOMPARE(service.getFileDiff(root.path(), QStringLiteral("binary.dat")),
             QStringLiteral("Binary file — preview unavailable"));

    relay::Account account;
    account.name = QStringLiteral("Relay Committer");
    account.email = QStringLiteral("relay@example.com");
    service.commitFiles(root.path(), {QStringLiteral("selected.txt")},
                        QStringLiteral("Selected only"), QStringLiteral("Commit body"), account);

    const auto status = runGit(root.path(), {QStringLiteral("status"),
                                             QStringLiteral("--porcelain=v1")});
    QVERIFY(!status.contains(QStringLiteral("selected.txt")));
    QVERIFY(status.contains(QStringLiteral("other.txt")));
    QVERIFY(status.contains(QStringLiteral("new.txt")));
    const auto identity = runGit(
        root.path(),
        {QStringLiteral("show"), QStringLiteral("-s"),
         QStringLiteral("--format=%an%x1f%ae%x1f%cn%x1f%ce%x1f%B"), QStringLiteral("HEAD")});
    QVERIFY(identity.startsWith(QStringLiteral(
        "Relay Committer\x1frelay@example.com\x1fRelay Committer\x1frelay@example.com\x1fSelected only")));
    QVERIFY(identity.contains(QStringLiteral("Commit body")));

    runGit(root.path(), {QStringLiteral("branch"), QStringLiteral("side")});
    service.switchBranch(root.path(), QStringLiteral("side"));
    QCOMPARE(service.readRepositorySummary(root.path()).branch, QStringLiteral("side"));
    QVERIFY_THROWS_EXCEPTION(
        relay::ProcessError,
        service.switchBranch(root.path(), QStringLiteral("bad branch")));
  }

  void commitsRenamesAndStagedDeletionsWithoutUnselectedChanges() {
    QTemporaryDir root;
    initRepository(root.path());
    writeFile(root.filePath(QStringLiteral("old.txt")), QByteArrayLiteral("original\n"));
    writeFile(root.filePath(QStringLiteral("gone.txt")), QByteArrayLiteral("remove\n"));
    writeFile(root.filePath(QStringLiteral("other.txt")), QByteArrayLiteral("untouched\n"));
    commitAll(root.path(), QStringLiteral("Initial"));
    runGit(root.path(), {QStringLiteral("mv"), QStringLiteral("old.txt"), QStringLiteral("new.txt")});
    runGit(root.path(), {QStringLiteral("rm"), QStringLiteral("gone.txt")});
    writeFile(root.filePath(QStringLiteral("other.txt")), QByteArrayLiteral("unselected\n"));
    runGit(root.path(), {QStringLiteral("add"), QStringLiteral("other.txt")});
    relay::Account account;
    account.name = QStringLiteral("Test"); account.email = QStringLiteral("test@example.com");
    relay::GitService service;
    service.commitFiles(root.path(), {QStringLiteral("new.txt"), QStringLiteral("gone.txt")},
                        QStringLiteral("Rename and delete"), {}, account);
    const auto tree = runGit(root.path(), {QStringLiteral("ls-tree"), QStringLiteral("--name-only"), QStringLiteral("HEAD")});
    QVERIFY(tree.contains(QStringLiteral("new.txt")));
    QVERIFY(!tree.contains(QStringLiteral("old.txt")));
    QVERIFY(!tree.contains(QStringLiteral("gone.txt")));
    QCOMPARE(runGit(root.path(), {QStringLiteral("show"), QStringLiteral("HEAD:other.txt")}), QStringLiteral("untouched"));
    QCOMPARE(service.readRepository(root.path()).files.size(), 1);
    const auto detail = service.readCommitDetail(root.path(), runGit(root.path(), {QStringLiteral("rev-parse"), QStringLiteral("HEAD")}));
    QCOMPARE(fileNamed(detail.files, QStringLiteral("new.txt")).path, QStringLiteral("new.txt"));
    const auto diff = service.readCommitFileDiff(root.path(), detail.fullHash, QStringLiteral("new.txt"));
    QVERIFY(diff.contains(QStringLiteral("rename from old.txt")));
    QVERIFY(diff.contains(QStringLiteral("rename to new.txt")));
  }

  void preservesUnusualPathsInStatusHistoryAndSelection() {
    QTemporaryDir root;
    initRepository(root.path());
    QStringList names{QStringLiteral("-dash [brackets].txt"), QString::fromUtf8("žluťoučký.txt"), QStringLiteral(" space .txt")};
#ifndef Q_OS_WIN
    names.append({QStringLiteral("name -> suffix.txt"), QStringLiteral("tab\tfile.txt"), QStringLiteral("line\nfile.txt"),
                  QStringLiteral("quote\"file.txt"), QStringLiteral(":(glob)*")});
#endif
    for (const auto& name : names) writeFile(root.path() + u'/' + name, QByteArrayLiteral("initial\n"));
    commitAll(root.path(), QStringLiteral("Initial"));
    for (const auto& name : names) writeFile(root.path() + u'/' + name, QByteArrayLiteral("changed\n"));
    writeFile(root.filePath(QStringLiteral("secret.txt")), QByteArrayLiteral("do not commit\n"));
    relay::GitService service;
    const auto repo = service.readRepository(root.path());
    QCOMPARE(repo.files.size(), names.size() + 1);
    QCOMPARE(service.readRepositorySummary(root.path()).changes, names.size() + 1);
    for (const auto& name : names) {
      QCOMPARE(fileNamed(repo.files, name).path, name);
      QVERIFY(service.getFileDiff(root.path(), name).contains(QStringLiteral("+changed")));
    }
    relay::Account account;
    account.name = QStringLiteral("Test"); account.email = QStringLiteral("test@example.com");
    for (const auto& name : names) {
      service.commitFiles(root.path(), {name}, QStringLiteral("One selected file"), {}, account);
      const auto hash = runGit(root.path(), {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
      const auto detail = service.readCommitDetail(root.path(), hash);
      QCOMPARE(detail.files.size(), 1);
      QCOMPARE(detail.files.constFirst().path, name);
      QVERIFY(service.readCommitFileDiff(root.path(), hash, name).contains(QStringLiteral("+changed")));
    }
    QCOMPARE(service.readRepository(root.path()).files.size(), 1);
    QCOMPARE(service.readRepository(root.path()).files.constFirst().path, QStringLiteral("secret.txt"));
  }

  void boundsUntrackedPreviews() {
    QTemporaryDir root;
    initRepository(root.path());
    QFile file(root.filePath(QStringLiteral("large.txt")));
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.resize(3 * 1024 * 1024));
    file.close();
    relay::GitService service;
    QVERIFY(service.getFileDiff(root.path(), QStringLiteral("large.txt")).contains(QStringLiteral("too large")));
  }

  void handlesRepositoryWithoutCommitsOrOrigin() {
    QTemporaryDir root;
    QVERIFY(root.isValid());
    initRepository(root.path());

    const relay::GitService service;
    const auto repository = service.readRepository(root.path());
    QCOMPARE(repository.branch, QStringLiteral("main"));
    QVERIFY(repository.history.isEmpty());
    QVERIFY(!repository.latestCommit.has_value());
    QVERIFY(!repository.firstCommit.has_value());
    QCOMPARE(repository.ahead, 0);
    QCOMPARE(repository.behind, 0);
    QVERIFY(!repository.hasUpstream);

    const auto summary = service.readRepositorySummary(root.path());
    QVERIFY(!summary.latestCommit.has_value());
    QVERIFY(!summary.firstCommit.has_value());
    const auto history = service.readHistoryPage(root.path());
    QVERIFY(history.commits.isEmpty());
    QVERIFY(history.head.isEmpty());
    QVERIFY(history.anchor.isEmpty());
    QVERIFY(history.endOfHistory);

    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.fetchOrigin(root.path()));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.pushOrigin(root.path()));
  }

  void oversizedDiffIsAPreviewMessageNotAnError() {
    QTemporaryDir root;
    initRepository(root.path());
    const auto path = QDir(root.path()).filePath(QStringLiteral("large.txt"));
    writeFile(path, QByteArrayLiteral("small\n"));
    commitAll(root.path(), QStringLiteral("Small file"));
    QByteArray large;
    const QByteArray line(79, 'x');
    while (large.size() < 25 * 1024 * 1024) large += line + '\n';
    writeFile(path, large);
    relay::GitService service;
    QCOMPARE(service.getFileDiff(root.path(), QStringLiteral("large.txt")),
             QStringLiteral("Diff is too large to preview (limit: 20 MiB)."));
    commitAll(root.path(), QStringLiteral("Large file"));
    const auto head = runGit(root.path(), {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    QCOMPARE(service.readCommitFileDiff(root.path(), head, QStringLiteral("large.txt")),
             QStringLiteral("Diff is too large to preview (limit: 20 MiB)."));
  }

  void signsCommitsWithTheAccountSshKey() {
    const auto keygen = QStandardPaths::findExecutable(QStringLiteral("ssh-keygen"));
    if (keygen.isEmpty()) QSKIP("ssh-keygen is not available.");
    QTemporaryDir root;
    // The developer's own Git configuration may already sign every commit.
    const auto previousGlobal = qgetenv("GIT_CONFIG_GLOBAL");
    const auto previousNoSystem = qgetenv("GIT_CONFIG_NOSYSTEM");
    qputenv("GIT_CONFIG_GLOBAL", root.filePath(QStringLiteral("empty-gitconfig")).toUtf8());
    qputenv("GIT_CONFIG_NOSYSTEM", "1");
    const auto restoreConfig = qScopeGuard([&] {
      if (previousGlobal.isNull()) qunsetenv("GIT_CONFIG_GLOBAL"); else qputenv("GIT_CONFIG_GLOBAL", previousGlobal);
      if (previousNoSystem.isNull()) qunsetenv("GIT_CONFIG_NOSYSTEM"); else qputenv("GIT_CONFIG_NOSYSTEM", previousNoSystem);
    });
    const auto repository = root.filePath(QStringLiteral("repository"));
    QVERIFY(QDir().mkpath(repository));
    initRepository(repository);
    const auto key = root.filePath(QStringLiteral("signing"));
    relay::ProcessRequest generate{keygen, {QStringLiteral("-q"), QStringLiteral("-t"), QStringLiteral("ed25519"),
                                            QStringLiteral("-N"), QString{}, QStringLiteral("-f"), key}};
    static_cast<void>(relay::ProcessRunner::run(generate));
    QVERIFY(QFileInfo::exists(key));

    relay::Account account;
    account.name = QStringLiteral("Signer");
    account.email = QStringLiteral("signer@example.test");
    relay::GitService service;
    writeFile(QDir(repository).filePath(QStringLiteral("unsigned.txt")), QByteArrayLiteral("plain\n"));
    service.commitFiles(repository, {QStringLiteral("unsigned.txt")}, QStringLiteral("Unsigned"), {}, account);
    QVERIFY(!service.readCommitDetail(repository, runGit(repository, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")})).isSigned);

    account.signingKey = key;
    writeFile(QDir(repository).filePath(QStringLiteral("signed.txt")), QByteArrayLiteral("signed\n"));
    service.commitFiles(repository, {QStringLiteral("signed.txt")}, QStringLiteral("Signed"), {}, account);
    auto head = runGit(repository, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    QVERIFY(service.readCommitDetail(repository, head).isSigned);
    QVERIFY(runGit(repository, {QStringLiteral("cat-file"), QStringLiteral("commit"), head}).contains(QStringLiteral("BEGIN SSH SIGNATURE")));
    // Commit-producing repository actions sign the same way.
    service.performAction(repository, relay::RepositoryAction::amendMessage, QStringLiteral("Signed again"), {head}, account);
    head = runGit(repository, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    QVERIFY(service.readCommitDetail(repository, head).isSigned);

    // Configuration already passed through GIT_CONFIG_* is kept, not replaced.
    const auto previousCount = qgetenv("GIT_CONFIG_COUNT");
    const auto previousKey = qgetenv("GIT_CONFIG_KEY_0");
    const auto previousValue = qgetenv("GIT_CONFIG_VALUE_0");
    qputenv("GIT_CONFIG_COUNT", "1");
    qputenv("GIT_CONFIG_KEY_0", "relay.test");
    qputenv("GIT_CONFIG_VALUE_0", "kept");
    const auto restore = qScopeGuard([&] {
      if (previousCount.isNull()) qunsetenv("GIT_CONFIG_COUNT"); else qputenv("GIT_CONFIG_COUNT", previousCount);
      if (previousKey.isNull()) qunsetenv("GIT_CONFIG_KEY_0"); else qputenv("GIT_CONFIG_KEY_0", previousKey);
      if (previousValue.isNull()) qunsetenv("GIT_CONFIG_VALUE_0"); else qputenv("GIT_CONFIG_VALUE_0", previousValue);
    });
    QProcessEnvironment environment;
    relay::GitService::addSigningConfiguration(environment, account);
    QCOMPARE(environment.value(QStringLiteral("GIT_CONFIG_COUNT")), QStringLiteral("4"));
    QVERIFY(!environment.contains(QStringLiteral("GIT_CONFIG_KEY_0")));
    QCOMPARE(environment.value(QStringLiteral("GIT_CONFIG_KEY_3")), QStringLiteral("commit.gpgsign"));
  }

  void searchesWholeHistoryByMessageAuthorAndHash() {
    QTemporaryDir root;
    initRepository(root.path());
    const auto commitAs = [&](const QString& name, const QString& email, const QString& subject, const QString& body) {
      auto environment = gitIdentity();
      environment.insert(QStringLiteral("GIT_AUTHOR_NAME"), name);
      environment.insert(QStringLiteral("GIT_AUTHOR_EMAIL"), email);
      runGit(root.path(), {QStringLiteral("commit"), QStringLiteral("--allow-empty"), QStringLiteral("-q"),
                           QStringLiteral("-m"), subject, QStringLiteral("-m"), body}, environment);
      return runGit(root.path(), {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    };
    const auto first = commitAs(QStringLiteral("Ada"), QStringLiteral("ada@example.com"), QStringLiteral("Initial"), QStringLiteral("Nothing special"));
    const auto body = commitAs(QStringLiteral("Ada"), QStringLiteral("ada@example.com"), QStringLiteral("Tidy"), QStringLiteral("Fixes the FROBNICATOR"));
    const auto byLinus = commitAs(QStringLiteral("Linus"), QStringLiteral("linus@example.com"), QStringLiteral("Merge work"), QStringLiteral("x"));
    for (int index = 0; index < 5; ++index)
      commitAs(QStringLiteral("Ada"), QStringLiteral("ada@example.com"), QStringLiteral("Repeat %1").arg(index), QStringLiteral("repeat"));

    relay::GitService service;
    const auto hashes = [](const relay::GitService::SearchResult& result) {
      QStringList list;
      for (const auto& commit : result.commits) list.append(commit.fullHash);
      return list;
    };
    // Message body, case-insensitive.
    QCOMPARE(hashes(service.searchHistory(root.path(), QStringLiteral("frobnicator"))), QStringList{body});
    // Author name and email; Git would AND --grep with --author.
    QCOMPARE(hashes(service.searchHistory(root.path(), QStringLiteral("linus"))), QStringList{byLinus});
    QCOMPARE(hashes(service.searchHistory(root.path(), QStringLiteral("linus@example"))), QStringList{byLinus});
    // A hash prefix, and characters that would be regular expressions.
    QCOMPARE(hashes(service.searchHistory(root.path(), first.left(10))), QStringList{first});
    QVERIFY(service.searchHistory(root.path(), QStringLiteral("Repeat .*")).commits.isEmpty());
    // Newest first, truncated at the limit.
    const auto limited = service.searchHistory(root.path(), QStringLiteral("repeat"), false, {}, 3);
    QCOMPARE(limited.commits.size(), 3);
    QVERIFY(limited.truncated);
    QCOMPARE(limited.commits.first().title, QStringLiteral("Repeat 4"));
    QVERIFY(!service.searchHistory(root.path(), QStringLiteral("repeat")).truncated);
    QVERIFY(service.searchHistory(root.path(), QStringLiteral("   ")).commits.isEmpty());
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError,
        static_cast<void>(service.searchHistory(root.path(), QStringLiteral("x"), false, QStringLiteral("--all"))));
  }

  void expandedSearchKeepsTheResultsBeforeIt() {
    // Author dates run backwards, and in the second round commit dates are
    // shuffled: neither may put a commit between results already shown.
    for (const bool shuffled : {false, true}) {
      QTemporaryDir root;
      initRepository(root.path());
      CommitStream history;
      QList<int> parents;
      for (int index = 0; index < 60; ++index) {
        const auto author = QByteArray(index % 5 == 0 ? "Needle Smith" : "Ada Lovelace") + " <author@example.test> " +
                            QByteArray::number(importStart - 60 * index) + " +0000";
        const auto message = QByteArray(index % 3 == 0 ? "Thread the needle" : "Something else");
        parents = {history.add(importStart + 60 * (shuffled ? index * 37 % 60 : index), parents, message, author)};
      }
      importCommits(root.path(), history.text);
      // 20 messages and 12 authors match, 4 commits through both.
      QStringList expected;
      for (const auto& line : runGit(root.path(), {QStringLiteral("log"), QStringLiteral("--format=%H %an %s")}).split(u'\n'))
        if (line.contains(QStringLiteral("needle"), Qt::CaseInsensitive)) expected.append(line.section(u' ', 0, 0));
      QCOMPARE(expected.size(), 28);

      const relay::GitService service;
      QStringList shown;
      for (const int limit : {5, 10, 28}) {
        const auto result = service.searchHistory(root.path(), QStringLiteral("needle"), false, {}, limit);
        const auto found = hashesOf(result.commits);
        QCOMPARE(found.size(), limit);
        QCOMPARE(result.truncated, limit < expected.size());
        QCOMPARE(found.first(shown.size()), shown);
        QCOMPARE(QSet<QString>(found.cbegin(), found.cend()).size(), found.size());
        if (!shuffled) QCOMPARE(found, expected.first(limit));
        shown = found;
      }
      shown.sort();
      expected.sort();
      QCOMPARE(shown, expected);
    }
  }

  void searchLimitHasADefaultAndAMaximum() {
    QTemporaryDir root;
    initRepository(root.path());
    CommitStream history;
    auto tip = history.add(importStart);
    while (history.count < 5001) tip = history.add(importStart + history.count, {tip});
    importCommits(root.path(), history.text);
    const relay::GitService service;
    const auto initial = service.searchHistory(root.path(), QStringLiteral("commit"));
    QCOMPARE(initial.commits.size(), 200);
    QVERIFY(initial.truncated);
    const auto maximum = service.searchHistory(root.path(), QStringLiteral("commit"), false, {}, std::numeric_limits<int>::max());
    QCOMPARE(maximum.commits.size(), 5000);
    QVERIFY(maximum.truncated);
    QCOMPARE(hashesOf(maximum.commits).first(200), hashesOf(initial.commits));
  }

  void comparesAMergeWithTheChosenParent() {
    QTemporaryDir root;
    initRepository(root.path());
    const auto git = [&root](const QStringList& arguments) { return runGit(root.path(), arguments); };
    const auto shared = QStringLiteral("shared.txt");
    const auto side = QStringLiteral("side.txt");
    const auto main = QStringLiteral("main.txt");
    const auto image = QStringLiteral("image.png");
    const auto writeShared = [&](const QByteArray& first, const QByteArray& last) {
      writeFile(root.filePath(shared), first + "\n2\n3\n4\n5\n6\n7\n8\n" + last + "\n");
    };
    QImage picture(8, 8, QImage::Format_ARGB32);
    picture.fill(Qt::red);
    QVERIFY(picture.save(root.filePath(image)));
    writeShared("first", "last");
    commitAll(root.path(), QStringLiteral("Root"));
    git({QStringLiteral("switch"), QStringLiteral("-q"), QStringLiteral("-c"), QStringLiteral("side")});
    writeShared("first", "last from side");
    writeFile(root.filePath(side), QByteArrayLiteral("side\n"));
    commitAll(root.path(), QStringLiteral("Side"));
    git({QStringLiteral("switch"), QStringLiteral("-q"), QStringLiteral("main")});
    writeShared("first from main", "last");
    writeFile(root.filePath(main), QByteArrayLiteral("main\n"));
    picture.fill(Qt::blue);
    QVERIFY(picture.save(root.filePath(image)));
    commitAll(root.path(), QStringLiteral("Main"));
    git({QStringLiteral("merge"), QStringLiteral("-q"), QStringLiteral("--no-ff"), QStringLiteral("-m"), QStringLiteral("Merge"), QStringLiteral("side")});
    // The merge, its parents, its tree and the root commit.
    const auto names = git({QStringLiteral("rev-parse"), QStringLiteral("HEAD"), QStringLiteral("HEAD^1"), QStringLiteral("HEAD^2"),
                            QStringLiteral("HEAD^{tree}"), QStringLiteral("HEAD~2")}).split(u'\n');
    QCOMPARE(names.size(), 5);
    const auto merge = names.at(0);
    const auto ordinary = names.at(2);
    const auto rootHash = names.at(4);

    const relay::GitService service;
    const auto pathsOf = [](const relay::CommitDetail& detail) {
      QStringList paths;
      for (const auto& file : detail.files) paths.append(file.path);
      return paths;
    };
    // Parent 1 is main, so the merge brought in what side had changed.
    const auto first = service.readCommitDetail(root.path(), merge);
    QCOMPARE(first.parentIndex, 1);
    QCOMPARE(first.parents, names.mid(1, 2));
    QCOMPARE(pathsOf(first), QStringList({shared, side}));
    QCOMPARE(first.added, 2);
    QCOMPARE(first.removed, 1);
    const auto fromSide = service.readCommitFileDiff(root.path(), merge, shared);
    QVERIFY(fromSide.contains(QStringLiteral("-last\n+last from side")));
    QVERIFY(!fromSide.contains(QStringLiteral("+first")));

    // Parent 2 is side, so it brought in what main had changed.
    const auto second = service.readCommitDetail(root.path(), merge, 2);
    QCOMPARE(second.parentIndex, 2);
    QCOMPARE(second.fullHash, first.fullHash);
    QCOMPARE(second.parents, first.parents);
    QCOMPARE(pathsOf(second), QStringList({image, main, shared}));
    QVERIFY(fileNamed(second.files, main).status == relay::FileStatus::added);
    const auto fromMain = service.readCommitFileDiff(root.path(), merge, shared, 2);
    QVERIFY(fromMain.contains(QStringLiteral("-first\n+first from main")));
    QVERIFY(!fromMain.contains(QStringLiteral("+last")));
    // The image before is the chosen parent's, not the first one's.
    const auto preview = service.readFilePreview(root.path(), image, merge, 2);
    QCOMPARE(preview.before.pixelColor(0, 0), QColor(Qt::red));
    QCOMPARE(preview.after.pixelColor(0, 0), QColor(Qt::blue));

    // A merge of three branches has a third parent, here the root commit.
    const auto octopus = git({QStringLiteral("commit-tree"), names.at(3), QStringLiteral("-p"), names.at(1), QStringLiteral("-p"), names.at(2),
                              QStringLiteral("-p"), rootHash, QStringLiteral("-m"), QStringLiteral("Octopus")});
    QCOMPARE(pathsOf(service.readCommitDetail(root.path(), octopus, 3)), QStringList({image, main, shared, side}));

    // A root commit compares with nothing, as its only choice.
    const auto rootDetail = service.readCommitDetail(root.path(), rootHash, 1);
    QVERIFY(rootDetail.isRoot);
    QCOMPARE(pathsOf(rootDetail), QStringList({image, shared}));
    QVERIFY(service.readCommitFileDiff(root.path(), rootHash, shared, 1).contains(QStringLiteral("+first")));

    // Any other parent is refused, whatever asks for it.
    const auto refuses = [](const int parentIndex, const auto& read) {
      try {
        read(parentIndex);
      } catch (const relay::ProcessError& error) {
        return error.qMessage() == QStringLiteral("This commit has no parent %1.").arg(parentIndex);
      }
      return false;
    };
    const auto detailOf = [&](const QString& hash) {
      return [&service, &root, hash](const int parentIndex) { static_cast<void>(service.readCommitDetail(root.path(), hash, parentIndex)); };
    };
    QVERIFY(refuses(0, detailOf(merge)));
    QVERIFY(refuses(-1, detailOf(merge)));
    QVERIFY(refuses(3, detailOf(merge)));
    QVERIFY(refuses(2, detailOf(ordinary)));
    QVERIFY(refuses(0, detailOf(rootHash)));
    QVERIFY(refuses(2, detailOf(rootHash)));
    QVERIFY(refuses(0, [&](const int index) { static_cast<void>(service.readCommitFileDiff(root.path(), merge, shared, index)); }));
    QVERIFY(refuses(3, [&](const int index) { static_cast<void>(service.readFilePreview(root.path(), shared, merge, index)); }));
  }

  void pagesAcrossCachedHistoryWindowsWithoutGapsOrRepeats() {
    QTemporaryDir root;
    initRepository(root.path());
    // 2,100 commits crosses the date-order window of 2,000.
    QByteArray stream;
    for (int index = 1; index <= 2100; ++index) {
      const auto message = QByteArray("commit ") + QByteArray::number(index);
      stream += "commit refs/heads/main\nmark :" + QByteArray::number(index) +
                "\ncommitter Fixture <fixture@example.test> " + QByteArray::number(1700000000 + index) +
                " +0000\ndata " + QByteArray::number(message.size()) + "\n" + message + "\n";
      if (index > 1) stream += "from :" + QByteArray::number(index - 1) + "\n";
      stream += "\n";
    }
    relay::ProcessRequest import{QStringLiteral("git"), {QStringLiteral("-C"), root.path(), QStringLiteral("fast-import"), QStringLiteral("--quiet")}};
    import.standardInput = stream;
    static_cast<void>(relay::ProcessRunner::run(import));
    runGit(root.path(), {QStringLiteral("reset"), QStringLiteral("-q"), QStringLiteral("--hard"), QStringLiteral("main")});
    const auto expected = runGit(root.path(), {QStringLiteral("rev-list"), QStringLiteral("HEAD")}).split(u'\n');
    QCOMPARE(expected.size(), 2100);

    relay::GitService service;
    for (const bool topological : {false, true}) {
      QStringList seen;
      auto page = service.readHistoryPage(root.path(), 0, 200, {}, false, {}, topological);
      for (const auto& commit : page.commits) seen.append(commit.fullHash);
      while (!page.endOfHistory) {
        page = service.readHistoryPage(root.path(), static_cast<int>(seen.size()), 200, page.anchor, false, {}, topological);
        QVERIFY(!page.commits.isEmpty());
        for (const auto& commit : page.commits) seen.append(commit.fullHash);
      }
      QCOMPARE(seen, expected);
    }
  }

  void datePagesContinueTheUnpagedWalk_data() {
    QTest::addColumn<QByteArray>("stream");
    QTest::addColumn<int>("count");
    QTest::addColumn<int>("pageSize");
    // Whether every window can continue the one before it, without counting
    // from the tip again.
    QTest::addColumn<bool>("continues");
    // Windows hold 2,000 commits, so each history meets their end twice. With
    // 70 commits to a page that happens in the middle of one.
    {
      CommitStream history;
      auto tip = history.add(importStart);
      while (history.count < 4000) tip = history.add(importStart + 60 * history.count, {tip});
      QTest::newRow("linear, ending with a window") << history.text << history.count << 50 << true;
    }
    {
      CommitStream history;
      auto time = importStart;
      auto tip = history.add(time);
      while (history.count < 4300) {
        auto left = tip;
        auto right = tip;
        for (int step = 0; step < 3; ++step) {
          left = history.add(time += 60, {left});
          right = history.add(time += 60, {right});
        }
        tip = history.add(time += 60, {left, right});
      }
      QTest::newRow("diamond merges") << history.text << history.count << 70 << true;
    }
    {
      // Two lines that never meet before the root, and one finished at the
      // beginning that is merged only at the tip.
      CommitStream history;
      auto time = importStart;
      const auto root = history.add(time);
      auto finished = root;
      for (int step = 0; step < 3; ++step) finished = history.add(time += 60, {finished});
      auto main = root;
      auto side = root;
      for (int step = 0; step < 2600; ++step) {
        main = history.add(time += 60, {main});
        if (step % 3 != 0) side = history.add(time += 60, {side});
      }
      history.add(time + 60, {main, side, finished});
      QTest::newRow("long side branches") << history.text << history.count << 50 << true;
    }
    {
      // Only the order in which Git finds commits decides here, and the short
      // side of each merge reaches its base before the long side does.
      CommitStream history;
      auto tip = history.add(importStart);
      while (history.count < 4300) {
        const auto brief = history.add(importStart, {tip});
        auto lengthy = tip;
        for (int step = 0; step < 4; ++step) lengthy = history.add(importStart, {lengthy});
        tip = history.add(importStart, {brief, lengthy});
      }
      QTest::newRow("equal timestamps") << history.text << history.count << 70 << true;
    }
    {
      // Commits older than their parents, so Git prints the parents first.
      CommitStream history;
      auto time = importStart;
      auto tip = history.add(time);
      while (history.count < 4300) {
        for (int step = 0; step < 10; ++step) tip = history.add(time += 60, {tip});
        const auto behind = history.add(time - 1800, {tip});
        tip = history.add(time += 60, {tip, behind});
      }
      QTest::newRow("a clock behind by half an hour") << history.text << history.count << 70 << true;
    }
    {
      // The commits from 1990 come last, long after all of their ancestors,
      // which a continuation then prints again by the thousand.
      CommitStream history;
      auto time = importStart;
      auto tip = history.add(time);
      while (history.count < 4300) {
        for (int step = 0; step < 100; ++step) tip = history.add(time += 60, {tip});
        const auto behind = history.add(631152000 + history.count, {tip});
        tip = history.add(time += 60, {tip, behind});
      }
      QTest::newRow("a clock behind by decades") << history.text << history.count << 50 << false;
    }
  }

  void datePagesContinueTheUnpagedWalk() {
    QFETCH(QByteArray, stream);
    QFETCH(int, count);
    QFETCH(int, pageSize);
    QFETCH(bool, continues);
    QTemporaryDir root;
    const auto repository = root.filePath(QStringLiteral("repository"));
    QVERIFY(QDir().mkpath(repository));
    initRepository(repository);
    importCommits(repository, stream);
    const auto expected = runGit(repository, {QStringLiteral("log"), QStringLiteral("--format=%H")}).split(u'\n');
    QCOMPARE(expected.size(), count);

    // Git's own trace tells how each window was read.
    const auto traceFile = root.filePath(QStringLiteral("trace.txt"));
    const auto previousTrace = qgetenv("GIT_TRACE");
    qputenv("GIT_TRACE", traceFile.toUtf8());
    const auto restoreTrace = qScopeGuard([&] {
      if (previousTrace.isNull()) qunsetenv("GIT_TRACE"); else qputenv("GIT_TRACE", previousTrace);
    });
    const relay::GitService service;
    const auto paged = pagedHashes(service, repository, pageSize);
    QCOMPARE(paged, expected);
    QCOMPARE(QSet<QString>(paged.cbegin(), paged.cend()).size(), paged.size());

    // One walk for each window, and one more where a continuation fell short.
    QFile trace(traceFile);
    QVERIFY(trace.open(QIODevice::ReadOnly));
    static const QRegularExpression walk(QStringLiteral("git log .*--skip=(\\d+)"));
    QStringList skipped;
    for (auto walks = walk.globalMatch(QString::fromUtf8(trace.readAll())); walks.hasNext();) skipped.append(walks.next().captured(1));
    QVERIFY2(skipped.size() >= 2 && skipped.size() <= 5, qPrintable(skipped.join(u' ')));
    QCOMPARE(skipped.count(QStringLiteral("0")) == skipped.size(), continues);

    // The last page knows that it is the last, even if it fills its window.
    const auto start = (count - 1) / pageSize * pageSize;
    const auto last = service.readHistoryPage(repository, start, pageSize, expected.first(), false, {}, false);
    QCOMPARE(hashesOf(last.commits), expected.mid(start));
    QVERIFY(last.endOfHistory);
  }

  void datePagesAgreeAcrossThreadsAndServices() {
    QTemporaryDir root;
    initRepository(root.path());
    CommitStream history;
    auto time = importStart;
    auto tip = history.add(time);
    while (history.count < 4300) {
      const auto behind = history.add(time - 1800, {tip});
      tip = history.add(time += 60, {tip, behind});
    }
    importCommits(root.path(), history.text);
    const auto expected = runGit(root.path(), {QStringLiteral("log"), QStringLiteral("--format=%H")}).split(u'\n');

    // The controller's workers share one service and its windows.
    const relay::GitService service;
    QThreadPool workers;
    const auto small = QtConcurrent::run(&workers, [&] { return pagedHashes(service, root.path(), 50); });
    const auto uneven = QtConcurrent::run(&workers, [&] { return pagedHashes(service, root.path(), 70); });
    QCOMPARE(small.result(), expected);
    QCOMPARE(uneven.result(), expected);

    // Another service has no windows before a page and counts to it instead.
    const relay::GitService fresh;
    const auto jump = fresh.readHistoryPage(root.path(), 2500, 50, expected.first(), false, {}, false);
    QCOMPARE(hashesOf(jump.commits), expected.mid(2500, 50));
    QVERIFY(!jump.endOfHistory);
  }

  void historySeparatorsInSubjectsCannotForgeCommits() {
    QTemporaryDir root;
    initRepository(root.path());
    CommitStream older;
    auto tip = older.add(importStart);
    while (older.count < 100) tip = older.add(importStart + older.count, {tip});
    importCommits(root.path(), older.text);
    const auto parent = runGit(root.path(), {QStringLiteral("rev-parse"), QStringLiteral("main")}).toLatin1();
    // The last subject in the window contains the old separators and
    // pretends to be the next commit, with a parent that does not exist.
    CommitStream newer{parent, {}, 0};
    tip = newer.add(importStart + 200, {}, "Forged\x1e" + parent + "\x1f" + parent.left(7) + "\x1f" + QByteArray(40, 'd') + "\x1fPretended");
    while (newer.count < 2000) tip = newer.add(importStart + 200 + newer.count, {tip});
    importCommits(root.path(), newer.text);

    const relay::GitService service;
    const auto expected = runGit(root.path(), {QStringLiteral("log"), QStringLiteral("--format=%H")}).split(u'\n');
    QCOMPARE(pagedHashes(service, root.path(), 50), expected);
    const auto result = service.searchHistory(root.path(), QStringLiteral("Forged"));
    QCOMPARE(result.commits.size(), 1);
    QCOMPARE(result.commits.first().fullHash, expected.at(1999));
    QVERIFY(result.commits.first().title.endsWith(QStringLiteral("Pretended")));
  }

  void pagesAnchoredHistoryAndDescribesRootMergeAndDeletion() {
    QTemporaryDir root;
    QVERIFY(root.isValid());
    populateHistoryFixture(root.path());
    const relay::GitService service;

    const auto first = service.readHistoryPage(root.path(), 0, 3);
    QCOMPARE(first.commits.size(), 3);
    QVERIFY(!first.endOfHistory);
    QVERIFY(!first.anchor.isEmpty());

    // Move HEAD after the first page. Later pages must remain anchored to the
    // original tip and neither include this commit nor lose a boundary item.
    writeFile(QDir(root.path()).filePath(QStringLiteral("moving.txt")),
              QByteArrayLiteral("new head\n"));
    commitAll(root.path(), QStringLiteral("Commit after paging began"));

    QList<relay::HistoryCommit> commits = first.commits;
    auto page = first;
    for (int iteration = 0; !page.endOfHistory && iteration < 10; ++iteration) {
      page = service.readHistoryPage(root.path(), static_cast<int>(commits.size()), 3,
                                     first.anchor);
      for (const auto& commit : page.commits) {
        const auto duplicate =
            std::any_of(commits.cbegin(), commits.cend(), [&commit](const auto& existing) {
              return existing.fullHash == commit.fullHash;
            });
        QVERIFY(!duplicate);
        commits.push_back(commit);
      }
    }
    QCOMPARE(commits.size(), 6);
    QCOMPARE(commits.constLast().title, QStringLiteral("Root commit"));
    QVERIFY(std::none_of(commits.cbegin(), commits.cend(), [](const auto& commit) {
      return commit.title == QStringLiteral("Commit after paging began");
    }));

    const auto rootDetail =
        service.readCommitDetail(root.path(), commitNamed(commits, QStringLiteral("Root commit")).fullHash);
    QVERIFY(rootDetail.isRoot);
    QVERIFY(rootDetail.parents.isEmpty());
    QCOMPARE(rootDetail.body, QStringLiteral("Body of the root commit."));
    QCOMPARE(rootDetail.author, QStringLiteral("Ada Lovelace"));
    QCOMPARE(rootDetail.committer, QStringLiteral("Grace Hopper"));
    QCOMPARE(rootDetail.files.size(), 1);
    QVERIFY(rootDetail.files.constFirst().status == relay::FileStatus::added);

    const auto mergeDetail = service.readCommitDetail(
        root.path(), commitNamed(commits, QStringLiteral("Merge side into main")).fullHash);
    QVERIFY(mergeDetail.isMerge);
    QCOMPARE(mergeDetail.parents.size(), 2);
    QCOMPARE(mergeDetail.files.size(), 1);
    QCOMPARE(mergeDetail.files.constFirst().path, QStringLiteral("side.txt"));

    const auto deletion = service.readCommitDetail(
        root.path(), commitNamed(commits, QStringLiteral("Remove the temporary file")).fullHash);
    QCOMPARE(deletion.files.size(), 1);
    QVERIFY(deletion.files.constFirst().status == relay::FileStatus::deleted);
    QCOMPARE(deletion.files.constFirst().removed, 1);
    QVERIFY(service.readCommitFileDiff(root.path(), rootDetail.fullHash, QStringLiteral("root.txt"))
                .contains(QStringLiteral("+root")));

    QVERIFY_THROWS_EXCEPTION(
        relay::ProcessError,
        static_cast<void>(
            service.readCommitDetail(root.path(), QStringLiteral("--bad"))));
    QVERIFY_THROWS_EXCEPTION(
        relay::ProcessError,
        static_cast<void>(service.readCommitDetail(root.path(), QString(40, u'0'))));
    QVERIFY_THROWS_EXCEPTION(
        relay::ProcessError,
        static_cast<void>(service.readCommitFileDiff(root.path(), first.anchor, {})));

    QTemporaryDir other;
    QVERIFY(other.isValid());
    initRepository(other.path());
    writeFile(QDir(other.path()).filePath(QStringLiteral("foreign.txt")),
              QByteArrayLiteral("foreign\n"));
    commitAll(other.path(), QStringLiteral("Only in the other repository"));
    const auto foreign = runGit(
        other.path(), {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    QVERIFY_THROWS_EXCEPTION(
        relay::ProcessError,
        static_cast<void>(service.readCommitDetail(root.path(), foreign)));
  }

  void clonesFetchesAndPushesLocalTransport() {
    QTemporaryDir root;
    QVERIFY(root.isValid());
    const auto server = QDir(root.path()).filePath(QStringLiteral("server.git"));
    runGit(root.path(), {QStringLiteral("init"), QStringLiteral("-q"), QStringLiteral("--bare"),
                         QStringLiteral("-b"), QStringLiteral("main"), server});

    const auto seed = QDir(root.path()).filePath(QStringLiteral("seed"));
    QVERIFY(QDir().mkpath(seed));
    initRepository(seed);
    writeFile(QDir(seed).filePath(QStringLiteral("file.txt")), QByteArrayLiteral("first\n"));
    commitAll(seed, QStringLiteral("Initial remote commit"));
    runGit(seed, {QStringLiteral("remote"), QStringLiteral("add"), QStringLiteral("origin"),
                  server});
    runGit(seed, {QStringLiteral("push"), QStringLiteral("-q"), QStringLiteral("origin"),
                  QStringLiteral("main")});

    const relay::GitService service;
    const auto clone = QDir(root.path()).filePath(QStringLiteral("clone"));
    const auto repository = service.cloneRepository(server, clone);
    QCOMPARE(repository.branch, QStringLiteral("main"));
    QCOMPARE(repository.history.constFirst().title, QStringLiteral("Initial remote commit"));
    service.fetchOrigin(clone);

    writeFile(QDir(clone).filePath(QStringLiteral("file.txt")),
              QByteArrayLiteral("first\nsecond\n"));
    relay::Account account;
    account.name = QStringLiteral("Push Test");
    account.email = QStringLiteral("push@example.com");
    service.commitFiles(clone, {QStringLiteral("file.txt")}, QStringLiteral("Pushed commit"),
                        {}, account);
    service.pushOrigin(clone);
    QVERIFY(runGit(server, {QStringLiteral("log"), QStringLiteral("--oneline"),
                            QStringLiteral("main")})
                .contains(QStringLiteral("Pushed commit")));

    QVERIFY(relay::GitService::isSshRemote(QStringLiteral("git@example.com:team/repo.git")));
    QVERIFY(relay::GitService::isSshRemote(QStringLiteral("ssh://git@example.com/repo.git")));
    QVERIFY(!relay::GitService::isSshRemote(QStringLiteral("https://example.com/repo.git")));
    QVERIFY(!relay::GitService::isSshRemote(QStringLiteral("C:\\repo")));
  }

  void forcePushesOnlyOverTheReviewedOriginTip() {
    QTemporaryDir root;
    QVERIFY(root.isValid());
    const QDir base(root.path());
    const auto server = base.filePath(QStringLiteral("server.git"));
    runGit(root.path(), {QStringLiteral("init"), QStringLiteral("-q"), QStringLiteral("--bare"),
                         QStringLiteral("-b"), QStringLiteral("main"), server});
    const auto other = base.filePath(QStringLiteral("other"));
    QVERIFY(QDir().mkpath(other));
    initRepository(other);
    writeFile(QDir(other).filePath(QStringLiteral("file.txt")), QByteArrayLiteral("first\n"));
    commitAll(other, QStringLiteral("Initial"));
    runGit(other, {QStringLiteral("remote"), QStringLiteral("add"), QStringLiteral("origin"), server});
    runGit(other, {QStringLiteral("push"), QStringLiteral("-q"), QStringLiteral("origin"), QStringLiteral("main")});

    const relay::GitService service;
    const auto clone = base.filePath(QStringLiteral("clone"));
    static_cast<void>(service.cloneRepository(server, clone));
    // Someone else's commit reaches origin and our fetch records it.
    writeFile(QDir(other).filePath(QStringLiteral("file.txt")), QByteArrayLiteral("theirs\n"));
    commitAll(other, QStringLiteral("Their commit"));
    runGit(other, {QStringLiteral("push"), QStringLiteral("-q"), QStringLiteral("origin"), QStringLiteral("main")});
    service.fetchOrigin(clone);
    const auto reviewed = runGit(clone, {QStringLiteral("rev-parse"), QStringLiteral("refs/remotes/origin/main")});
    writeFile(QDir(clone).filePath(QStringLiteral("file.txt")), QByteArrayLiteral("ours\n"));
    commitAll(clone, QStringLiteral("Our rewrite"));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.pushOrigin(clone));

    // A hash other than the current tracking tip is refused before pushing.
    const auto initial = runGit(clone, {QStringLiteral("rev-parse"), QStringLiteral("HEAD~1")});
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.pushOrigin(clone, {}, {}, {}, initial));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.pushOrigin(clone, {}, {}, {}, QStringLiteral("--force")));

    // Origin moved after the fetch: the lease refuses and nothing changes.
    writeFile(QDir(other).filePath(QStringLiteral("file.txt")), QByteArrayLiteral("later\n"));
    commitAll(other, QStringLiteral("Later commit"));
    runGit(other, {QStringLiteral("push"), QStringLiteral("-q"), QStringLiteral("origin"), QStringLiteral("main")});
    const auto later = runGit(server, {QStringLiteral("rev-parse"), QStringLiteral("main")});
    try {
      service.pushOrigin(clone, {}, {}, {}, reviewed);
      QFAIL("A stale lease must not force push.");
    } catch (const relay::ProcessError& failure) {
      QVERIFY(failure.qMessage().contains(QStringLiteral("new commits since your last fetch")));
    }
    QCOMPARE(runGit(server, {QStringLiteral("rev-parse"), QStringLiteral("main")}), later);

    // Rebased on what is now origin's tip, then forced over exactly it.
    runGit(other, {QStringLiteral("push"), QStringLiteral("-q"), QStringLiteral("--force"), QStringLiteral("origin"),
                   reviewed + QStringLiteral(":refs/heads/main")});
    service.pushOrigin(clone, {}, {}, {}, reviewed);
    QCOMPARE(runGit(server, {QStringLiteral("rev-parse"), QStringLiteral("main")}),
             runGit(clone, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")}));
    QCOMPARE(runGit(clone, {QStringLiteral("rev-parse"), QStringLiteral("--abbrev-ref"), QStringLiteral("@{upstream}")}),
             QStringLiteral("origin/main"));
  }

  void deletesOriginBranchOnlyAtTheReviewedTip() {
    QTemporaryDir root;
    QVERIFY(root.isValid());
    const QDir base(root.path());
    const auto server = base.filePath(QStringLiteral("server.git"));
    runGit(root.path(), {QStringLiteral("init"), QStringLiteral("-q"), QStringLiteral("--bare"),
                         QStringLiteral("-b"), QStringLiteral("main"), server});
    const auto other = base.filePath(QStringLiteral("other"));
    QVERIFY(QDir().mkpath(other));
    initRepository(other);
    writeFile(QDir(other).filePath(QStringLiteral("file.txt")), QByteArrayLiteral("first\n"));
    commitAll(other, QStringLiteral("Initial"));
    runGit(other, {QStringLiteral("remote"), QStringLiteral("add"), QStringLiteral("origin"), server});
    runGit(other, {QStringLiteral("push"), QStringLiteral("-q"), QStringLiteral("origin"), QStringLiteral("main"),
                   QStringLiteral("main:refs/heads/topic/old"), QStringLiteral("main:refs/heads/moving")});

    const relay::GitService service;
    const auto clone = base.filePath(QStringLiteral("clone"));
    static_cast<void>(service.cloneRepository(server, clone));
    const auto tip = runGit(clone, {QStringLiteral("rev-parse"), QStringLiteral("refs/remotes/origin/topic/old")});
    const auto exists = [&server](const QString& branch) {
      return !runGit(server, {QStringLiteral("for-each-ref"), QStringLiteral("refs/heads/") + branch}).isEmpty();
    };

    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.deleteOriginBranch(clone, QStringLiteral("main"), tip));
    QVERIFY(exists(QStringLiteral("main")));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.deleteOriginBranch(clone, QStringLiteral("--all"), tip));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.deleteOriginBranch(clone, QStringLiteral("missing"), tip));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.deleteOriginBranch(clone, QStringLiteral("topic/old"), QStringLiteral("HEAD")));

    // Someone pushes to the branch after our fetch: the lease refuses.
    writeFile(QDir(other).filePath(QStringLiteral("file.txt")), QByteArrayLiteral("more\n"));
    commitAll(other, QStringLiteral("More work"));
    runGit(other, {QStringLiteral("push"), QStringLiteral("-q"), QStringLiteral("origin"), QStringLiteral("main:refs/heads/moving")});
    try {
      service.deleteOriginBranch(clone, QStringLiteral("moving"), tip);
      QFAIL("A stale lease must not delete the branch.");
    } catch (const relay::ProcessError& failure) {
      QVERIFY(failure.qMessage().contains(QStringLiteral("new commits since your last fetch")));
    }
    QVERIFY(exists(QStringLiteral("moving")));

    service.deleteOriginBranch(clone, QStringLiteral("topic/old"), tip);
    QVERIFY(!exists(QStringLiteral("topic/old")));
    QVERIFY(runGit(clone, {QStringLiteral("for-each-ref"), QStringLiteral("refs/remotes/origin/topic/old")}).isEmpty());
  }

  void comparesBranchesLikeAPullRequest() {
    QTemporaryDir root;
    QVERIFY(root.isValid());
    const auto repository = root.path();
    initRepository(repository);
    writeFile(QDir(repository).filePath(QStringLiteral("shared.txt")), QByteArrayLiteral("base\n"));
    commitAll(repository, QStringLiteral("Base"));
    runGit(repository, {QStringLiteral("switch"), QStringLiteral("-q"), QStringLiteral("-c"), QStringLiteral("feature")});
    writeFile(QDir(repository).filePath(QStringLiteral("feature.txt")), QByteArrayLiteral("one\ntwo\n"));
    commitAll(repository, QStringLiteral("Feature one"));
    writeFile(QDir(repository).filePath(QStringLiteral("shared.txt")), QByteArrayLiteral("feature\n"));
    commitAll(repository, QStringLiteral("Feature two"));
    runGit(repository, {QStringLiteral("switch"), QStringLiteral("-q"), QStringLiteral("main")});
    writeFile(QDir(repository).filePath(QStringLiteral("main.txt")), QByteArrayLiteral("main\n"));
    commitAll(repository, QStringLiteral("Main moved on"));
    runGit(repository, {QStringLiteral("update-ref"), QStringLiteral("refs/remotes/origin/feature"), QStringLiteral("feature~1")});

    const relay::GitService service;
    const auto comparison = service.compareBranches(repository, QStringLiteral("refs/heads/main"), QStringLiteral("refs/heads/feature"));
    QCOMPARE(comparison.ahead.size(), 2);
    QCOMPARE(comparison.ahead.first().title, QStringLiteral("Feature two"));
    QCOMPARE(comparison.behind.size(), 1);
    QCOMPARE(comparison.behind.first().title, QStringLiteral("Main moved on"));
    QVERIFY(!comparison.truncated);
    // Files changed on feature since it left main; main's own change is not one.
    QCOMPARE(comparison.files.size(), 2);
    QCOMPARE(comparison.added, 3);
    QVERIFY(std::none_of(comparison.files.cbegin(), comparison.files.cend(),
                         [](const relay::ChangedFile& file) { return file.path == QStringLiteral("main.txt"); }));
    const auto diff = service.readComparisonFileDiff(repository, comparison.mergeBase, comparison.compareHash, QStringLiteral("shared.txt"));
    QVERIFY(diff.contains(QStringLiteral("-base")));
    QVERIFY(diff.contains(QStringLiteral("+feature")));

    const auto remote = service.compareBranches(repository, QStringLiteral("refs/remotes/origin/feature"), QStringLiteral("refs/heads/feature"));
    QCOMPARE(remote.ahead.size(), 1);
    QVERIFY(remote.behind.isEmpty());

    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, static_cast<void>(service.compareBranches(repository, QStringLiteral("main"), QStringLiteral("refs/heads/feature"))));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, static_cast<void>(service.compareBranches(repository, QStringLiteral("refs/heads/missing"), QStringLiteral("refs/heads/feature"))));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, static_cast<void>(service.compareBranches(repository, QStringLiteral("refs/tags/x"), QStringLiteral("refs/heads/feature"))));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, static_cast<void>(service.readComparisonFileDiff(repository, QStringLiteral("--output=x"), comparison.compareHash, QStringLiteral("shared.txt"))));
  }

  void commitsWithValidatedCoAuthorTrailers() {
    using relay::GitService;
    QCOMPARE(GitService::parseCoAuthors(QStringLiteral(" Ada Lovelace <ada@example.com>,\nGrace <grace@example.com>, ada <ADA@example.com>"),
                                        QStringLiteral("me@example.com")),
             (QStringList{QStringLiteral("Ada Lovelace <ada@example.com>"), QStringLiteral("Grace <grace@example.com>")}));
    QVERIFY(GitService::parseCoAuthors(QStringLiteral("Me <ME@example.com>"), QStringLiteral("me@example.com")).isEmpty());
    for (const auto& invalid : {QStringLiteral("ada@example.com"), QStringLiteral("<ada@example.com>"), QStringLiteral("Ada <not-an-email>"),
                                QStringLiteral("Ada <a@b.c> extra"), QStringLiteral("Ada <a@b.c>\x01"), QStringLiteral("Ada <a b@c.d>")})
      QVERIFY_THROWS_EXCEPTION(relay::ProcessError, static_cast<void>(GitService::parseCoAuthors(invalid)));

    QTemporaryDir root;
    QVERIFY(root.isValid());
    initRepository(root.path());
    writeFile(QDir(root.path()).filePath(QStringLiteral("file.txt")), QByteArrayLiteral("one\n"));
    relay::Account account;
    account.name = QStringLiteral("Committer");
    account.email = QStringLiteral("committer@example.com");
    const GitService service;
    service.commitFiles(root.path(), {QStringLiteral("file.txt")}, QStringLiteral("Pair work"), QStringLiteral("Body"), account,
                        {QStringLiteral("Ada <ada@example.com>"), QStringLiteral("Committer <committer@example.com>")});
    QCOMPARE(runGit(root.path(), {QStringLiteral("log"), QStringLiteral("-1"), QStringLiteral("--format=%B")}),
             QStringLiteral("Pair work\n\nBody\n\nCo-authored-by: Ada <ada@example.com>"));
    writeFile(QDir(root.path()).filePath(QStringLiteral("file.txt")), QByteArrayLiteral("two\n"));
    // A caller bypassing the parser still cannot inject another trailer.
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.commitFiles(root.path(), {QStringLiteral("file.txt")}, QStringLiteral("x"), {}, account,
                                                                      {QStringLiteral("Ada <ada@example.com>\nSigned-off-by: Eve <eve@example.com>")}) );
  }

  void pushesListsAndDeletesTagsOnOrigin() {
    QTemporaryDir root;
    QVERIFY(root.isValid());
    const QDir base(root.path());
    const auto server = base.filePath(QStringLiteral("server.git"));
    runGit(root.path(), {QStringLiteral("init"), QStringLiteral("-q"), QStringLiteral("--bare"), QStringLiteral("-b"), QStringLiteral("main"), server});
    const auto local = base.filePath(QStringLiteral("local"));
    QVERIFY(QDir().mkpath(local));
    initRepository(local);
    writeFile(QDir(local).filePath(QStringLiteral("file.txt")), QByteArrayLiteral("one\n"));
    commitAll(local, QStringLiteral("One"));
    runGit(local, {QStringLiteral("remote"), QStringLiteral("add"), QStringLiteral("origin"), server});
    runGit(local, {QStringLiteral("push"), QStringLiteral("-q"), QStringLiteral("origin"), QStringLiteral("main")});
    runGit(local, {QStringLiteral("tag"), QStringLiteral("v1.0")});
    runGit(local, {QStringLiteral("tag"), QStringLiteral("-a"), QStringLiteral("v1.1"), QStringLiteral("-m"), QStringLiteral("Annotated")});

    const relay::GitService service;
    QVERIFY(service.listOriginTags(local).isEmpty());
    service.pushOriginTag(local, QStringLiteral("v1.0"));
    service.pushOriginTag(local, QStringLiteral("v1.1"));
    auto tags = service.listOriginTags(local);
    QCOMPARE(tags.size(), 2);
    QCOMPARE(tags.first().first, QStringLiteral("v1.0"));
    QCOMPARE(tags.first().second, runGit(local, {QStringLiteral("rev-parse"), QStringLiteral("v1.0")}));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.pushOriginTag(local, QStringLiteral("missing")));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.pushOriginTag(local, QStringLiteral("--force")));

    // A different local v1.0 does not replace origin's.
    writeFile(QDir(local).filePath(QStringLiteral("file.txt")), QByteArrayLiteral("two\n"));
    commitAll(local, QStringLiteral("Two"));
    runGit(local, {QStringLiteral("tag"), QStringLiteral("--force"), QStringLiteral("v1.0")});
    try {
      service.pushOriginTag(local, QStringLiteral("v1.0"));
      QFAIL("A different tag must not replace origin's.");
    } catch (const relay::ProcessError& failure) {
      QVERIFY(failure.qMessage().contains(QStringLiteral("already has a different tag")));
    }
    QCOMPARE(service.listOriginTags(local).first().second, tags.first().second);

    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.deleteOriginTag(local, QStringLiteral("v1.0"),
        runGit(local, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")})));
    QCOMPARE(service.listOriginTags(local).size(), 2);
    service.deleteOriginTag(local, QStringLiteral("v1.0"), tags.first().second);
    tags = service.listOriginTags(local);
    QCOMPARE(tags.size(), 1);
    QCOMPARE(tags.first().first, QStringLiteral("v1.1"));
    // Local tags are untouched.
    QVERIFY(!runGit(local, {QStringLiteral("tag"), QStringLiteral("--list"), QStringLiteral("v1.0")}).isEmpty());
  }

  void isSshRemoteRejectsUrlsWithSchemesAndOptionPrefixes() {
    QVERIFY(relay::GitService::isSshRemote(QStringLiteral("git@github.com:owner/repo.git")));
    QVERIFY(relay::GitService::isSshRemote(QStringLiteral("ssh://git@github.com/owner/repo.git")));
    QVERIFY(!relay::GitService::isSshRemote(QStringLiteral("https://ghp_token@github.com:443/owner/repo.git")));
    QVERIFY(!relay::GitService::isSshRemote(QStringLiteral("http://user@example.com:8080/repo.git")));
    QVERIFY(!relay::GitService::isSshRemote(QStringLiteral("file://user@host:1/path")));
    QVERIFY(!relay::GitService::isSshRemote(QStringLiteral("ext::sh -c id@host:repo")));
    QVERIFY(!relay::GitService::isSshRemote(QStringLiteral("-oProxyCommand=id@host:repo")));
  }
};

QTEST_APPLESS_MAIN(GitServiceTest)
#include "tst_git_service.moc"
