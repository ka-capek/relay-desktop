#include "relay/conflict_resolution.hpp"
#include "relay/git_service.hpp"
#include "relay/process_runner.hpp"
#include "relay/relay_controller.hpp"
#include "test_shard.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <chrono>

namespace {
using relay::RepositoryAction;
const relay::Account identity{.name = QStringLiteral("Relay Test"), .email = QStringLiteral("test@example.com")};
QString git(const QString& root, QStringList arguments) {
  arguments.prepend(root);
  arguments.prepend(QStringLiteral("-C"));
  relay::ProcessRequest request(QStringLiteral("git"), arguments);
  for (const auto& prefix : {QStringLiteral("GIT_AUTHOR_"), QStringLiteral("GIT_COMMITTER_")}) {
    request.environment.insert(prefix + QStringLiteral("NAME"), identity.name);
    request.environment.insert(prefix + QStringLiteral("EMAIL"), identity.email);
  }
  return QString::fromUtf8(relay::ProcessRunner::run(request).standardOutput).trimmed();
}
void write(const QString& root, const QString& name, const QByteArray& contents) {
  QFile file(root + u'/' + name);
  QVERIFY(file.open(QIODevice::WriteOnly));
  QCOMPARE(file.write(contents), contents.size());
}
QByteArray read(const QString& root, const QString& name) {
  QFile file(root + u'/' + name);
  if (!file.open(QIODevice::ReadOnly)) return {};
  return file.readAll();
}
void commit(const QString& root, const QString& message = QStringLiteral("change")) {
  git(root, {QStringLiteral("add"), QStringLiteral("--all")});
  git(root, {QStringLiteral("commit"), QStringLiteral("-m"), message});
}
void init(const QString& root) {
  git(root, {QStringLiteral("init"), QStringLiteral("-b"), QStringLiteral("main")});
  git(root, {QStringLiteral("config"), QStringLiteral("user.name"), identity.name});
  git(root, {QStringLiteral("config"), QStringLiteral("user.email"), identity.email});
  git(root, {QStringLiteral("config"), QStringLiteral("core.autocrlf"), QStringLiteral("false")});
  write(root, QStringLiteral("file.txt"), "base\n");
  commit(root, QStringLiteral("initial"));
}
void divergent(const QString& root) {
  init(root);
  git(root, {QStringLiteral("switch"), QStringLiteral("-c"), QStringLiteral("topic")});
  write(root, QStringLiteral("file.txt"), "topic\n");
  commit(root, QStringLiteral("topic"));
  git(root, {QStringLiteral("switch"), QStringLiteral("main")});
  write(root, QStringLiteral("file.txt"), "main\n");
  commit(root, QStringLiteral("main"));
}
}

class GitWorkflowsTest final : public QObject {
  Q_OBJECT
 private slots:
  void originUrlValidationProtectsCredentialsAndSeparatePushDestination() {
    QTemporaryDir dir; const auto root = dir.path(); init(root);
    relay::GitService service;
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.setOriginRemote(root, QStringLiteral("ssh://user:password@example.com/repo")));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.setOriginRemote(root, QStringLiteral("SSH:///repo")));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.setOriginRemote(root, QStringLiteral("https://example.com/repo?token=value")));
    service.setOriginRemote(root, QStringLiteral("https://example.com/repo"));
    git(root, {QStringLiteral("config"), QStringLiteral("remote.origin.pushurl"), QStringLiteral("https://example.net/old")});
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.setOriginRemote(root, QStringLiteral("https://example.com/new"), true));
    QCOMPARE(service.originRemoteUrl(root), QStringLiteral("https://example.com/repo"));
    QCOMPARE(service.originRemoteUrl(root, true), QStringLiteral("https://example.net/old"));
  }

  void createAndManageBranches() {
    QTemporaryDir dir;
    relay::GitService service;
    const auto root = dir.path() + QStringLiteral("/new repository");
    const auto created = service.createRepository(root);
    QVERIFY(!created.hasHead);
    QCOMPARE(created.branch, QStringLiteral("main"));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.createRepository(root));
    write(root, QStringLiteral("file.txt"), "base\n");
    commit(root);
    service.createBranch(root, QStringLiteral("topic"));
    service.performAction(root, RepositoryAction::renameBranch, QStringLiteral("renamed"));
    QCOMPARE(service.readRepository(root).branch, QStringLiteral("renamed"));
    service.switchBranch(root, QStringLiteral("main"));
    service.performAction(root, RepositoryAction::deleteBranch, QStringLiteral("renamed"));
    QVERIFY(!service.readRepository(root).branches.contains(QStringLiteral("renamed")));
    service.createBranch(root, QStringLiteral("unmerged"));
    write(root, QStringLiteral("another.txt"), "unmerged\n"); commit(root);
    service.switchBranch(root, QStringLiteral("main"));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.performAction(root, RepositoryAction::deleteBranch, QStringLiteral("unmerged")));
    service.performAction(root, RepositoryAction::mergeBranch, QStringLiteral("unmerged"), {}, identity);
    service.performAction(root, RepositoryAction::deleteBranch, QStringLiteral("unmerged"));
    QVERIFY(QFileInfo::exists(root + QStringLiteral("/another.txt")));
  }

  void stashAndRestoreTrackedAndUntrackedChanges() {
    QTemporaryDir dir; const auto root = dir.path(); init(root);
    relay::GitService service;
    write(root, QStringLiteral("file.txt"), "modified\n");
    write(root, QStringLiteral("untracked.txt"), "new\n");
    service.performAction(root, RepositoryAction::stash, QStringLiteral("unfinished work"));
    auto state = service.readRepository(root);
    QVERIFY(state.files.isEmpty());
    QCOMPARE(state.stashes.size(), 1);
    QVERIFY(state.stashes.first().description.contains(QStringLiteral("unfinished work")));
    const auto hash = state.stashes.first().hash;
    service.performAction(root, RepositoryAction::applyStash, hash);
    QCOMPARE(read(root, QStringLiteral("file.txt")), QByteArray("modified\n"));
    QCOMPARE(read(root, QStringLiteral("untracked.txt")), QByteArray("new\n"));
    QCOMPARE(service.readRepository(root).stashes.size(), 1);
    service.performAction(root, RepositoryAction::dropStash, hash);
    QVERIFY(service.readRepository(root).stashes.isEmpty());
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.performAction(root, RepositoryAction::dropStash, hash));
  }

  void stashRestoreRespectsConfiguredWindowsLineEndings() {
    QTemporaryDir dir; const auto root = dir.path(); init(root);
    git(root, {QStringLiteral("config"), QStringLiteral("core.autocrlf"), QStringLiteral("true")});
    write(root, QStringLiteral("file.txt"), "modified\r\n");
    relay::GitService service;
    service.performAction(root, RepositoryAction::stash);
    const auto state = service.readRepository(root);
    QCOMPARE(state.stashes.size(), 1);
    service.performAction(root, RepositoryAction::applyStash, state.stashes.first().hash);
    QCOMPARE(read(root, QStringLiteral("file.txt")), QByteArray("modified\r\n"));
  }

  void discardIsSelectiveAndRecoverable() {
    QTemporaryDir dir; const auto root = dir.path(); init(root);
    relay::GitService service;
    write(root, QStringLiteral("file.txt"), "modified\n");
    write(root, QStringLiteral("other.txt"), "keep\n");
    service.performAction(root, RepositoryAction::discardFiles, {}, {QStringLiteral("file.txt")});
    QCOMPARE(read(root, QStringLiteral("file.txt")), QByteArray("base\n"));
    QCOMPARE(read(root, QStringLiteral("other.txt")), QByteArray("keep\n"));
    const auto state = service.readRepository(root);
    QCOMPARE(state.stashes.size(), 1);
    QVERIFY(state.stashes.first().description.contains(QStringLiteral("discarding")));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.performAction(root, RepositoryAction::discardFiles, {}, {QStringLiteral("../outside")}));
  }

  void discardRestoresStagedRenameAndDeletionWithoutTouchingOtherIndexEntries() {
    QTemporaryDir dir; const auto root = dir.path(); init(root);
    write(root, QStringLiteral("keep.txt"), "base\n"); commit(root);
    git(root, {QStringLiteral("mv"), QStringLiteral("file.txt"), QStringLiteral("renamed.txt")});
    write(root, QStringLiteral("keep.txt"), "staged\n");
    git(root, {QStringLiteral("add"), QStringLiteral("keep.txt")});
    write(root, QStringLiteral("keep.txt"), "unstaged\n");
    relay::GitService service;
    service.performAction(root, RepositoryAction::discardFiles, {}, {QStringLiteral("renamed.txt")});
    QCOMPARE(read(root, QStringLiteral("file.txt")), QByteArray("base\n"));
    QVERIFY(!QFileInfo::exists(root + QStringLiteral("/renamed.txt")));
    QCOMPARE(read(root, QStringLiteral("keep.txt")), QByteArray("unstaged\n"));
    QCOMPARE(git(root, {QStringLiteral("show"), QStringLiteral(":keep.txt")}), QStringLiteral("staged"));
    git(root, {QStringLiteral("rm"), QStringLiteral("file.txt")});
    service.performAction(root, RepositoryAction::discardFiles, {}, {QStringLiteral("file.txt")});
    QCOMPARE(read(root, QStringLiteral("file.txt")), QByteArray("base\n"));
    QCOMPARE(read(root, QStringLiteral("keep.txt")), QByteArray("unstaged\n"));
    QCOMPARE(git(root, {QStringLiteral("show"), QStringLiteral(":keep.txt")}), QStringLiteral("staged"));
  }

  void stashPreservesIndexOnlyChangesAndLiteralUntrackedNames() {
    QTemporaryDir dir; const auto root = dir.path(); init(root);
    write(root, QStringLiteral("file.txt"), "staged\n");
    git(root, {QStringLiteral("add"), QStringLiteral("file.txt")});
    write(root, QStringLiteral("file.txt"), "base\n");
#ifndef Q_OS_WIN
    const auto name = QStringLiteral(":(glob)*");
#else
    const auto name = QStringLiteral("untracked.txt");
#endif
    write(root, name, "untracked\n");
    relay::GitService service;
    service.performAction(root, RepositoryAction::stash);
    const auto state = service.readRepository(root);
    QVERIFY(state.files.isEmpty());
    service.performAction(root, RepositoryAction::applyStash, state.stashes.first().hash);
    QCOMPARE(read(root, QStringLiteral("file.txt")), QByteArray("base\n"));
    QCOMPARE(git(root, {QStringLiteral("show"), QStringLiteral(":file.txt")}), QStringLiteral("staged"));
    QCOMPARE(read(root, name), QByteArray("untracked\n"));
  }

  void stashRefusesTrackedFileReplacedByDirectoryWithIgnoredData() {
    QTemporaryDir dir; const auto root = dir.path(); init(root);
    write(root, QStringLiteral(".gitignore"), "*.secret\n");
    write(root, QStringLiteral("other.txt"), "base\n"); commit(root);
    QVERIFY(QFile::remove(root + QStringLiteral("/file.txt")));
    QVERIFY(QDir().mkdir(root + QStringLiteral("/file.txt")));
    write(root, QStringLiteral("file.txt/local.secret"), "preserve me\n");
    write(root, QStringLiteral("other.txt"), "changed\n");
    relay::GitService service;
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.performAction(root, RepositoryAction::stash));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.performAction(root, RepositoryAction::discardFiles, {}, {QStringLiteral("other.txt")}));
    QCOMPARE(read(root, QStringLiteral("file.txt/local.secret")), QByteArray("preserve me\n"));
    QCOMPARE(read(root, QStringLiteral("other.txt")), QByteArray("changed\n"));
    QVERIFY(service.readRepository(root).stashes.isEmpty());
  }

  void graphWorksOnUnbornBranchWithExistingOtherBranches() {
    QTemporaryDir dir; const auto root = dir.path(); init(root);
    git(root, {QStringLiteral("switch"), QStringLiteral("--orphan"), QStringLiteral("empty")});
    relay::GitService service;
    QVERIFY(service.readHistoryPage(root).commits.isEmpty());
    QCOMPARE(service.readHistoryPage(root, 0, 50, {}, true).commits.size(), 1);
  }

  void graphHistoryIncludesOtherBranchesAndKeepsPagingSnapshot() {
    QTemporaryDir dir; const auto root = dir.path(); divergent(root);
    relay::GitService service;
    const auto normal = service.readHistoryPage(root);
    QCOMPARE(normal.commits.size(), 2);
    const auto graph = service.readHistoryPage(root, 0, 1, {}, true);
    QVERIFY(graph.anchor.contains(u'|'));
    service.createBranch(root, QStringLiteral("later"));
    write(root, QStringLiteral("late.txt"), "late\n"); commit(root);
    const auto rest = service.readHistoryPage(root, 1, 50, graph.anchor, true);
    QCOMPARE(rest.commits.size(), 2);
    QVERIFY(std::none_of(rest.commits.cbegin(), rest.commits.cend(), [](const auto& c) { return c.title == QStringLiteral("change"); }));
  }

  void conflictsCanBeResolvedAndContinued() {
    QTemporaryDir dir; const auto root = dir.path(); divergent(root);
    relay::GitService service;
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.performAction(root, RepositoryAction::mergeBranch, QStringLiteral("topic"), {}, identity));
    auto state = service.readRepository(root);
    QCOMPARE(state.pendingOperation, QStringLiteral("merge"));
    QCOMPARE(state.conflictedFiles, QStringList{QStringLiteral("file.txt")});
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.createBranch(root, QStringLiteral("wrong")));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.performAction(root, RepositoryAction::continueOperation, {}, {}, identity));
    service.performAction(root, RepositoryAction::resolveTheirs, {}, {QStringLiteral("file.txt")});
    QCOMPARE(read(root, QStringLiteral("file.txt")), QByteArray("topic\n"));
    QVERIFY(service.readRepository(root).conflictedFiles.isEmpty());
    service.performAction(root, RepositoryAction::continueOperation, {}, {}, identity);
    QVERIFY(service.readRepository(root).pendingOperation.isEmpty());
    QCOMPARE(git(root, {QStringLiteral("show"), QStringLiteral("-s"), QStringLiteral("--format=%P")}).split(u' ').size(), 2);
  }

  void abortRestoresOriginalBranch() {
    QTemporaryDir dir; const auto root = dir.path(); divergent(root);
    relay::GitService service;
    const auto before = git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.performAction(root, RepositoryAction::mergeBranch, QStringLiteral("topic"), {}, identity));
    service.performAction(root, RepositoryAction::abortOperation);
    QCOMPARE(git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")}), before);
    QCOMPARE(read(root, QStringLiteral("file.txt")), QByteArray("main\n"));
    QVERIFY(service.readRepository(root).files.isEmpty());
  }

  void revertAndUndoPreserveContentAndHistory() {
    QTemporaryDir dir; const auto root = dir.path(); init(root);
    relay::GitService service;
    write(root, QStringLiteral("file.txt"), "second\n"); commit(root, QStringLiteral("second"));
    auto hash = git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    service.performAction(root, RepositoryAction::revertCommit, hash, {}, identity);
    QCOMPARE(read(root, QStringLiteral("file.txt")), QByteArray("base\n"));
    QCOMPARE(git(root, {QStringLiteral("rev-list"), QStringLiteral("--count"), QStringLiteral("HEAD")}), QStringLiteral("3"));
    hash = git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    service.performAction(root, RepositoryAction::undoCommit, hash);
    QCOMPARE(read(root, QStringLiteral("file.txt")), QByteArray("base\n"));
    QCOMPARE(service.readRepository(root).files.size(), 1);
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.performAction(root, RepositoryAction::undoCommit, hash));
  }

  void amendMessageDoesNotCommitUnrelatedStagedFilesAndTagsAreLocal() {
    QTemporaryDir dir; const auto root = dir.path(); init(root);
    relay::GitService service;
    const auto hash = git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    write(root, QStringLiteral("unrelated.txt"), "keep staged\n");
    git(root, {QStringLiteral("add"), QStringLiteral("unrelated.txt")});
    service.performAction(root, RepositoryAction::amendMessage, QStringLiteral("Corrected title\n\nBody"), {hash}, identity);
    QCOMPARE(git(root, {QStringLiteral("log"), QStringLiteral("-1"), QStringLiteral("--format=%s")}), QStringLiteral("Corrected title"));
    QVERIFY(!git(root, {QStringLiteral("ls-tree"), QStringLiteral("--name-only"), QStringLiteral("HEAD")}).contains(QStringLiteral("unrelated.txt")));
    QVERIFY(git(root, {QStringLiteral("diff"), QStringLiteral("--cached"), QStringLiteral("--name-only")}).contains(QStringLiteral("unrelated.txt")));
    const auto amended = git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    service.performAction(root, RepositoryAction::createTag, QStringLiteral("v1.0.0"), {amended});
    QVERIFY(service.readRepository(root).tags.contains(QStringLiteral("v1.0.0")));
    service.performAction(root, RepositoryAction::deleteTag, QStringLiteral("v1.0.0"));
    QVERIFY(service.readRepository(root).tags.isEmpty());
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.performAction(root, RepositoryAction::amendMessage, QStringLiteral("wrong"), {hash}, identity));
  }

  void undoInitialCommitKeepsFilesAndCanCommitAgain() {
    QTemporaryDir dir; const auto root = dir.path(); init(root);
    relay::GitService service;
    service.performAction(root, RepositoryAction::undoCommit);
    auto state = service.readRepository(root);
    QVERIFY(!state.hasHead);
    QCOMPARE(read(root, QStringLiteral("file.txt")), QByteArray("base\n"));
    QCOMPARE(state.files.size(), 1);
    service.commitFiles(root, {QStringLiteral("file.txt")}, QStringLiteral("initial again"), {}, identity);
    QVERIFY(service.readRepository(root).hasHead);
  }

  void rebaseConflictsCanContinueAndPublishedCommitsAreProtected() {
    QTemporaryDir dir; const auto root = dir.path(); divergent(root);
    relay::GitService service;
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.performAction(root, RepositoryAction::rebaseBranch, QStringLiteral("topic"), {}, identity));
    QCOMPARE(service.readRepository(root).pendingOperation, QStringLiteral("rebase"));
    service.performAction(root, RepositoryAction::resolveTheirs, {}, {QStringLiteral("file.txt")});
    service.performAction(root, RepositoryAction::continueOperation, {}, {}, identity);
    QVERIFY(service.readRepository(root).pendingOperation.isEmpty());
    QCOMPARE(service.readRepository(root).branch, QStringLiteral("main"));
    QCOMPARE(read(root, QStringLiteral("file.txt")), QByteArray("main\n"));
    git(root, {QStringLiteral("update-ref"), QStringLiteral("refs/remotes/origin/main"), QStringLiteral("HEAD")});
    const auto head = git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.performAction(root, RepositoryAction::rebaseBranch, QStringLiteral("topic"), {}, identity));
    QCOMPARE(git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")}), head);
  }

  void rebasesPublishedCommitsOnlyWhenConfirmed() {
    QTemporaryDir dir;
    const auto root = dir.path();
    const auto server = root + QStringLiteral("/server.git");
    const auto work = root + QStringLiteral("/work");
    QVERIFY(QDir().mkpath(work));
    init(work);
    git(root, {QStringLiteral("init"), QStringLiteral("--bare"), QStringLiteral("-b"), QStringLiteral("main"), server});
    git(work, {QStringLiteral("remote"), QStringLiteral("add"), QStringLiteral("origin"), server});
    git(work, {QStringLiteral("switch"), QStringLiteral("-c"), QStringLiteral("feature")});
    write(work, QStringLiteral("feature.txt"), "feature\n");
    commit(work, QStringLiteral("published feature"));
    git(work, {QStringLiteral("push"), QStringLiteral("-u"), QStringLiteral("origin"), QStringLiteral("main"), QStringLiteral("feature")});
    write(work, QStringLiteral("local.txt"), "local\n");
    commit(work, QStringLiteral("local feature"));
    git(work, {QStringLiteral("switch"), QStringLiteral("main")});
    write(work, QStringLiteral("main.txt"), "main\n");
    commit(work, QStringLiteral("main moved"));
    git(work, {QStringLiteral("switch"), QStringLiteral("feature")});

    relay::GitService service;
    const auto plan = service.planRebase(work, QStringLiteral("main"));
    QCOMPARE(plan.onto, QStringLiteral("refs/heads/main"));
    QCOMPARE(plan.replayed, 2);
    QCOMPARE(plan.published, 1);
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, static_cast<void>(service.planRebase(work, QStringLiteral("--all"))));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, static_cast<void>(service.planRebase(work, QStringLiteral("missing"))));
    const auto before = git(work, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.performAction(work, RepositoryAction::rebaseBranch, plan.onto, {}, identity));
    QCOMPARE(git(work, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")}), before);

    service.performAction(work, RepositoryAction::rebasePublished, plan.onto, {}, identity);
    QCOMPARE(git(work, {QStringLiteral("log"), QStringLiteral("--format=%s"), QStringLiteral("-3")}),
             QStringLiteral("local feature\npublished feature\nmain moved"));
    const auto state = service.readRepository(work);
    QCOMPARE(state.ahead, 3);
    QCOMPARE(state.behind, 1);
    // The usual follow-up: a force push over exactly the fetched origin tip.
    service.pushOrigin(work, {}, {}, {}, git(work, {QStringLiteral("rev-parse"), QStringLiteral("refs/remotes/origin/feature")}));
    QCOMPARE(git(server, {QStringLiteral("rev-parse"), QStringLiteral("feature")}), git(work, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")}));
  }

  void recreatedMergeConflictUsesTheRebaseSequencer() {
    QTemporaryDir dir; const auto root = dir.path(); divergent(root);
    relay::GitService service;
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, git(root, {QStringLiteral("merge"), QStringLiteral("topic")}));
    write(root, QStringLiteral("file.txt"), "resolved\n"); commit(root, QStringLiteral("resolved merge"));
    const auto original = git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    git(root, {QStringLiteral("switch"), QStringLiteral("-c"), QStringLiteral("newbase"), QStringLiteral("HEAD~2")});
    write(root, QStringLiteral("base.txt"), "new base\n"); commit(root);
    git(root, {QStringLiteral("switch"), QStringLiteral("main")});
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.performAction(root, RepositoryAction::rebaseBranch, QStringLiteral("newbase"), {}, identity));
    QVERIFY(QFileInfo::exists(root + QStringLiteral("/.git/MERGE_HEAD")));
    QCOMPARE(service.readRepository(root).pendingOperation, QStringLiteral("rebase"));
    service.performAction(root, RepositoryAction::abortOperation);
    QCOMPARE(git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")}), original);
    QCOMPARE(service.readRepository(root).branch, QStringLiteral("main"));
    QVERIFY(service.readRepository(root).pendingOperation.isEmpty());
  }

  void refusesUndoOfKnownPublishedCommit() {
    QTemporaryDir dir; const auto root = dir.path(); init(root);
    relay::GitService service;
    write(root, QStringLiteral("file.txt"), "second\n"); commit(root);
    git(root, {QStringLiteral("update-ref"), QStringLiteral("refs/remotes/origin/main"), QStringLiteral("HEAD")});
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.performAction(root, RepositoryAction::undoCommit));
  }

  void multiCherryPickValidatesBeforeApplyingAndPreservesOrder() {
    QTemporaryDir dir; const auto root = dir.path(); init(root);
    relay::GitService service;
    service.createBranch(root, QStringLiteral("topic"));
    write(root, QStringLiteral("topic.txt"), "first\n"); commit(root, QStringLiteral("first"));
    const auto first = git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    write(root, QStringLiteral("topic.txt"), "second\n"); commit(root, QStringLiteral("second"));
    const auto second = git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    service.switchBranch(root, QStringLiteral("main"));
    const auto original = git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.performAction(root, RepositoryAction::cherryPick, {}, {first, QStringLiteral("--all")}, identity));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.performAction(root, RepositoryAction::cherryPick, {}, {first, first}, identity));
    QCOMPARE(git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")}), original);
    QVERIFY(!QFileInfo::exists(root + QStringLiteral("/topic.txt")));
    service.performAction(root, RepositoryAction::cherryPick, {}, {first, second}, identity);
    QCOMPARE(read(root, QStringLiteral("topic.txt")), QByteArray("second\n"));
    QCOMPARE(git(root, {QStringLiteral("log"), QStringLiteral("-2"), QStringLiteral("--format=%s")}), QStringLiteral("second\nfirst"));
    QVERIFY(service.readRepository(root).pendingOperation.isEmpty());
  }

  void multiCherryPickIncludesMergeAgainstFirstParent() {
    QTemporaryDir dir; const auto root = dir.path(); init(root);
    relay::GitService service;
    service.createBranch(root, QStringLiteral("topic"));
    write(root, QStringLiteral("topic.txt"), "topic\n"); commit(root);
    service.switchBranch(root, QStringLiteral("main"));
    git(root, {QStringLiteral("merge"), QStringLiteral("--no-ff"), QStringLiteral("-m"), QStringLiteral("merge topic"), QStringLiteral("topic")});
    const auto merge = git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    write(root, QStringLiteral("next.txt"), "next\n"); commit(root);
    const auto next = git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    git(root, {QStringLiteral("switch"), QStringLiteral("-c"), QStringLiteral("destination"), merge + QStringLiteral("^1")});
    service.performAction(root, RepositoryAction::cherryPick, {}, {merge, next}, identity);
    QCOMPARE(read(root, QStringLiteral("topic.txt")), QByteArray("topic\n"));
    QCOMPARE(read(root, QStringLiteral("next.txt")), QByteArray("next\n"));
    QVERIFY(service.readRepository(root).pendingOperation.isEmpty());
  }

  void multiCherryPickConflictCanAbortContinueOrSkip_data() {
    QTest::addColumn<int>("action");
    QTest::newRow("abort") << static_cast<int>(RepositoryAction::abortOperation);
    QTest::newRow("continue") << static_cast<int>(RepositoryAction::continueOperation);
    QTest::newRow("skip") << static_cast<int>(RepositoryAction::skipOperation);
  }

  void multiCherryPickConflictCanAbortContinueOrSkip() {
    QFETCH(int, action);
    QTemporaryDir dir; const auto root = dir.path(); divergent(root);
    relay::GitService service;
    service.switchBranch(root, QStringLiteral("topic"));
    const auto conflict = git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    write(root, QStringLiteral("first.txt"), "first\n"); commit(root, QStringLiteral("first"));
    const auto first = git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    write(root, QStringLiteral("last.txt"), "last\n"); commit(root, QStringLiteral("last"));
    const auto last = git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    service.switchBranch(root, QStringLiteral("main"));
    const auto original = git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.performAction(root, RepositoryAction::cherryPick, {}, {first, conflict, last}, identity));
    QCOMPARE(read(root, QStringLiteral("first.txt")), QByteArray("first\n"));
    QCOMPARE(service.readRepository(root).pendingOperation, QStringLiteral("cherry-pick"));
    const auto operation = static_cast<RepositoryAction>(action);
    if (operation == RepositoryAction::continueOperation)
      service.performAction(root, RepositoryAction::resolveTheirs, {}, {QStringLiteral("file.txt")});
    service.performAction(root, operation, {}, {}, identity);
    QVERIFY(service.readRepository(root).pendingOperation.isEmpty());
    if (operation == RepositoryAction::abortOperation) {
      QCOMPARE(git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")}), original);
      QVERIFY(!QFileInfo::exists(root + QStringLiteral("/first.txt")));
      QVERIFY(!QFileInfo::exists(root + QStringLiteral("/last.txt")));
    } else {
      QCOMPARE(read(root, QStringLiteral("last.txt")), QByteArray("last\n"));
      QCOMPARE(read(root, QStringLiteral("file.txt")), operation == RepositoryAction::continueOperation ? QByteArray("topic\n") : QByteArray("main\n"));
    }
  }

  void remoteCheckoutAndCherryPick() {
    QTemporaryDir dir; const auto root = dir.path(); init(root);
    relay::GitService service;
    service.createBranch(root, QStringLiteral("topic"));
    write(root, QStringLiteral("topic.txt"), "topic\n"); commit(root);
    const auto hash = git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
    service.switchBranch(root, QStringLiteral("main"));
    service.performAction(root, RepositoryAction::cherryPick, hash, {}, identity);
    QCOMPARE(read(root, QStringLiteral("topic.txt")), QByteArray("topic\n"));
    git(root, {QStringLiteral("remote"), QStringLiteral("add"), QStringLiteral("origin"), root});
    git(root, {QStringLiteral("update-ref"), QStringLiteral("refs/remotes/origin/remote-topic"), hash});
    QVERIFY(service.readRepository(root).remoteBranches.contains(QStringLiteral("origin/remote-topic")));
    service.performAction(root, RepositoryAction::checkoutRemote, QStringLiteral("origin/remote-topic"));
    QCOMPARE(service.readRepository(root).branch, QStringLiteral("remote-topic"));
    QVERIFY(service.readRepository(root).hasUpstream);
    // origin/main has a local namesake: checking it out switches to local main.
    git(root, {QStringLiteral("update-ref"), QStringLiteral("refs/remotes/origin/main"), QStringLiteral("refs/heads/main")});
    service.performAction(root, RepositoryAction::checkoutRemote, QStringLiteral("origin/main"));
    QCOMPARE(service.readRepository(root).branch, QStringLiteral("main"));
  }

  void controllerPublishesConflictAfterGitFailure() {
    QTemporaryDir dir; const auto root = dir.path(); divergent(root);
    relay::RelayControllerConfig config;
    config.storeFile = dir.path() + QStringLiteral("/../relay-workflow-state.json");
    QTemporaryDir store;
    config.storeFile = store.path() + QStringLiteral("/state.json");
    config.synchronizeAccountsOnStart = false;
    relay::RelayController controller(config);
    QSignalSpy failed(&controller, &relay::RelayController::operationFailed);
    controller.start();
    controller.openRepository(root);
    QTRY_VERIFY(controller.currentRepository());
    controller.executeRepositoryAction(RepositoryAction::mergeBranch, QStringLiteral("topic"));
    QTRY_COMPARE(failed.size(), 1);
    QCOMPARE(controller.currentRepository()->pendingOperation, QStringLiteral("merge"));
    QCOMPARE(controller.currentRepository()->conflictedFiles.size(), 1);
    controller.executeRepositoryAction(RepositoryAction::abortOperation);
    QTRY_VERIFY(controller.currentRepository()->pendingOperation.isEmpty());
  }

  void rewritesUnpublishedCommitsOnly() {
    QTemporaryDir directory;
    const auto root = directory.path();
    init(root);
    git(root, {QStringLiteral("update-ref"), QStringLiteral("refs/remotes/origin/main"), QStringLiteral("HEAD")});
    for (const auto& name : {QStringLiteral("A"), QStringLiteral("B"), QStringLiteral("C"), QStringLiteral("D")}) {
      write(root, name + QStringLiteral(".txt"), name.toUtf8());
      commit(root, name);
    }
    const relay::GitService service;
    const auto commits = service.readUnpublishedCommits(root);
    QCOMPARE(commits.size(), 4);
    QCOMPARE(commits.first().message, QStringLiteral("D"));
    const auto hash = [&commits](const QString& message) {
      for (const auto& commit : commits) if (commit.message == message) return commit.fullHash;
      return QString{};
    };
    const auto published = git(root, {QStringLiteral("rev-parse"), QStringLiteral("refs/remotes/origin/main")});
    const QList<relay::CommitRewriteStep> plan{{hash(QStringLiteral("A")), false, QStringLiteral("A renamed, it's \"quoted\"")},
        {hash(QStringLiteral("C")), false, QStringLiteral("C and B\n\nBody")}, {hash(QStringLiteral("B")), true, {}},
        {hash(QStringLiteral("D")), false, {}}};

    // Every unpublished commit exactly once, nothing published, and a message for squashes.
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.rewriteUnpublishedCommits(root, plan.mid(1), identity));
    auto withPublished = plan;
    withPublished[3].hash = published;
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.rewriteUnpublishedCommits(root, withPublished, identity));
    auto firstSquash = plan;
    firstSquash[0].squash = true;
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.rewriteUnpublishedCommits(root, firstSquash, identity));
    auto noMessage = plan;
    noMessage[1].message.clear();
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.rewriteUnpublishedCommits(root, noMessage, identity));
    write(root, QStringLiteral("dirty.txt"), "dirty");
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.rewriteUnpublishedCommits(root, plan, identity));
    QFile::remove(root + QStringLiteral("/dirty.txt"));
    QCOMPARE(service.readUnpublishedCommits(root).first().fullHash, commits.first().fullHash);

    service.rewriteUnpublishedCommits(root, plan, identity);
    QCOMPARE(git(root, {QStringLiteral("log"), QStringLiteral("--format=%s"), QStringLiteral("HEAD")}),
             QStringLiteral("D\nC and B\nA renamed, it's \"quoted\"\ninitial"));
    QCOMPARE(git(root, {QStringLiteral("log"), QStringLiteral("-1"), QStringLiteral("--format=%b"), QStringLiteral("HEAD~1")}), QStringLiteral("Body"));
    QCOMPARE(git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD~3")}), published);
    QCOMPARE(read(root, QStringLiteral("B.txt")), QByteArray("B"));
    QVERIFY(git(root, {QStringLiteral("status"), QStringLiteral("--porcelain")}).isEmpty());
    QVERIFY(!QFileInfo::exists(root + QStringLiteral("/.git/relay-rewrite")));
  }

  void rewritesFromTheRootAndAbortsAConflictingOrder() {
    QTemporaryDir directory;
    const auto root = directory.path();
    init(root);
    write(root, QStringLiteral("file.txt"), "one\n");
    commit(root, QStringLiteral("one"));
    write(root, QStringLiteral("file.txt"), "two\n");
    commit(root, QStringLiteral("two"));
    const relay::GitService service;
    const auto commits = service.readUnpublishedCommits(root);
    QCOMPARE(commits.size(), 3);
    const auto original = commits.first().fullHash;

    // Swapping two edits of the same line conflicts; abort restores everything.
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.rewriteUnpublishedCommits(root,
        {{commits.at(2).fullHash, false, {}}, {commits.at(0).fullHash, false, {}}, {commits.at(1).fullHash, false, {}}}, identity));
    QCOMPARE(service.readRepository(root).pendingOperation, QStringLiteral("rebase"));
    service.performAction(root, RepositoryAction::abortOperation, {}, {}, identity);
    QCOMPARE(git(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")}), original);
    QVERIFY(!QFileInfo::exists(root + QStringLiteral("/.git/relay-rewrite")));

    service.rewriteUnpublishedCommits(root, {{commits.at(2).fullHash, false, QStringLiteral("everything")},
        {commits.at(1).fullHash, true, {}}, {commits.at(0).fullHash, true, {}}}, identity);
    QCOMPARE(git(root, {QStringLiteral("log"), QStringLiteral("--format=%s")}), QStringLiteral("everything"));
    QCOMPARE(read(root, QStringLiteral("file.txt")), QByteArray("two\n"));
  }
  void conflictMarkersParseAndCompose() {
    const auto text = QStringLiteral("a\n<<<<<<< HEAD\nx\ny\n=======\nz\n>>>>>>> topic\nb");
    const auto segments = relay::parseConflictMarkers(text);
    QVERIFY(segments);
    QCOMPARE(segments->size(), 3);
    QCOMPARE(segments->at(0).lines, QStringList{QStringLiteral("a\n")});
    QVERIFY(segments->at(1).conflict);
    QCOMPARE(segments->at(1).current, (QStringList{QStringLiteral("x\n"), QStringLiteral("y\n")}));
    QCOMPARE(segments->at(1).incoming, QStringList{QStringLiteral("z\n")});
    QCOMPARE(segments->at(2).lines, QStringList{QStringLiteral("b")});
    QCOMPARE(relay::conflictCount(*segments), 1);

    // Undecided blocks keep their markers; decided ones take chosen lines in order.
    QCOMPARE(relay::composeConflictResolution(*segments, {}), text);
    relay::ConflictChoice choice{{true, false}, {true}, false, true};
    QCOMPARE(relay::composeConflictResolution(*segments, {choice}), QStringLiteral("a\nx\nz\nb"));
    choice.incomingFirst = true;
    QCOMPARE(relay::composeConflictResolution(*segments, {choice}), QStringLiteral("a\nz\nx\nb"));
    QCOMPARE(relay::composeConflictResolution(*segments, {{{false, false}, {false}, false, true}}), QStringLiteral("a\nb"));

    // diff3 base sections, CRLF endings and larger marker sizes.
    const auto diff3 = relay::parseConflictMarkers(QStringLiteral(
        "<<<<<<<<< ours\r\n======= kept\r\n||||||||| base\r\nold\r\n=========\r\nnew\r\n>>>>>>>>> theirs\r\n"));
    QVERIFY(diff3);
    QCOMPARE(diff3->size(), 1);
    QCOMPARE(diff3->at(0).current, QStringList{QStringLiteral("======= kept\r\n")});
    QCOMPARE(diff3->at(0).base, QStringList{QStringLiteral("old\r\n")});
    QCOMPARE(diff3->at(0).incoming, QStringList{QStringLiteral("new\r\n")});

    QVERIFY(!relay::parseConflictMarkers(QStringLiteral("<<<<<<< a\nx\n=======\ny\n")));
    QVERIFY(!relay::parseConflictMarkers(QStringLiteral("<<<<<<< a\n<<<<<<< b\n=======\n>>>>>>> c\n")));
    QCOMPARE(relay::conflictCount(*relay::parseConflictMarkers(QStringLiteral("======= alone\n>>>>>>> x\n"))), 0);
  }

  void conflictFileResolvesLineByLineAndStages() {
    QTemporaryDir dir; const auto root = dir.path(); init(root);
    write(root, QStringLiteral("file.txt"), "one\ntwo\nthree\n"); commit(root);
    git(root, {QStringLiteral("switch"), QStringLiteral("-c"), QStringLiteral("topic")});
    write(root, QStringLiteral("file.txt"), "one\nTWO topic\nthree\n"); commit(root);
    git(root, {QStringLiteral("switch"), QStringLiteral("main")});
    write(root, QStringLiteral("file.txt"), "one\nTWO main\nthree\n"); commit(root);
    git(root, {QStringLiteral("config"), QStringLiteral("merge.conflictStyle"), QStringLiteral("diff3")});
    relay::GitService service;
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.performAction(root, RepositoryAction::mergeBranch, QStringLiteral("topic"), {}, identity));

    auto conflict = service.readConflictFile(root, QStringLiteral("file.txt"));
    QCOMPARE(conflict.path, QStringLiteral("file.txt"));
    QCOMPARE(relay::conflictCount(conflict.segments), 1);
    QCOMPARE(conflict.segments.at(0).lines, QStringList{QStringLiteral("one\n")});
    QCOMPARE(conflict.segments.at(1).current, QStringList{QStringLiteral("TWO main\n")});
    QCOMPARE(conflict.segments.at(1).base, QStringList{QStringLiteral("two\n")});
    QCOMPARE(conflict.segments.at(1).incoming, QStringList{QStringLiteral("TWO topic\n")});
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.readConflictFile(root, QStringLiteral("missing.txt")));

    // Results with markers, and files changed since reading, are refused.
    const auto unresolved = relay::composeConflictResolution(conflict.segments, {});
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.saveConflictResolution(root, QStringLiteral("file.txt"), conflict.contentHash, unresolved));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.saveConflictResolution(root, QStringLiteral("file.txt"), QString(64, u'0'), QStringLiteral("x\n")));
    QCOMPARE(read(root, QStringLiteral("file.txt")).toStdString(), unresolved.toUtf8().toStdString());

    const auto resolved = relay::composeConflictResolution(conflict.segments, {{{true}, {true}, true, true}});
    QCOMPARE(resolved, QStringLiteral("one\nTWO topic\nTWO main\nthree\n"));
    service.saveConflictResolution(root, QStringLiteral("file.txt"), conflict.contentHash, resolved);
    QCOMPARE(read(root, QStringLiteral("file.txt")), resolved.toUtf8());
    QVERIFY(service.readRepository(root).conflictedFiles.isEmpty());
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.readConflictFile(root, QStringLiteral("file.txt")));
    service.performAction(root, RepositoryAction::continueOperation, {}, {}, identity);
    QCOMPARE(git(root, {QStringLiteral("show"), QStringLiteral("HEAD:file.txt")}), QStringLiteral("one\nTWO topic\nTWO main\nthree"));
  }

  void conflictFileKeepsCrLfBomAndEditsMadeBeforeOpening() {
    QTemporaryDir dir; const auto root = dir.path(); init(root);
    write(root, QStringLiteral("file.txt"), "\xEF\xBB\xBFone\r\ntwo\r\n"); commit(root);
    git(root, {QStringLiteral("switch"), QStringLiteral("-c"), QStringLiteral("topic")});
    write(root, QStringLiteral("file.txt"), "\xEF\xBB\xBFone\r\ntopic\r\n"); commit(root);
    git(root, {QStringLiteral("switch"), QStringLiteral("main")});
    write(root, QStringLiteral("file.txt"), "\xEF\xBB\xBFone\r\nmain\r\n"); commit(root);
    relay::GitService service;
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.performAction(root, RepositoryAction::mergeBranch, QStringLiteral("topic"), {}, identity));
    // An edit outside the markers survives line-by-line resolution.
    auto bytes = read(root, QStringLiteral("file.txt"));
    bytes.replace("one\r\n", "ONE\r\n");
    write(root, QStringLiteral("file.txt"), bytes);
#ifndef Q_OS_WIN
    QFile::setPermissions(root + QStringLiteral("/file.txt"), QFile::permissions(root + QStringLiteral("/file.txt")) | QFileDevice::ExeOwner);
#endif
    const auto conflict = service.readConflictFile(root, QStringLiteral("file.txt"));
    QCOMPARE(conflict.segments.at(1).current, QStringList{QStringLiteral("main\r\n")});
    const auto resolved = relay::composeConflictResolution(conflict.segments, {{{false}, {true}, false, true}});
    service.saveConflictResolution(root, QStringLiteral("file.txt"), conflict.contentHash, resolved);
    QCOMPARE(read(root, QStringLiteral("file.txt")), QByteArray("\xEF\xBB\xBFONE\r\ntopic\r\n"));
#ifndef Q_OS_WIN
    QVERIFY(QFile::permissions(root + QStringLiteral("/file.txt")).testFlag(QFileDevice::ExeOwner));
#endif
  }

  void conflictFileRefusesBinaryAndDeletedSides() {
    QTemporaryDir dir; const auto root = dir.path(); init(root);
    write(root, QStringLiteral("data.bin"), QByteArray("a\0b\n", 4));
    write(root, QStringLiteral("gone.txt"), "keep\n"); commit(root);
    git(root, {QStringLiteral("switch"), QStringLiteral("-c"), QStringLiteral("topic")});
    write(root, QStringLiteral("data.bin"), QByteArray("t\0b\n", 4));
    QFile::remove(root + QStringLiteral("/gone.txt")); commit(root);
    git(root, {QStringLiteral("switch"), QStringLiteral("main")});
    write(root, QStringLiteral("data.bin"), QByteArray("m\0b\n", 4));
    write(root, QStringLiteral("gone.txt"), "changed\n"); commit(root);
    relay::GitService service;
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.performAction(root, RepositoryAction::mergeBranch, QStringLiteral("topic"), {}, identity));
    QCOMPARE(service.readRepository(root).conflictedFiles.size(), 2);
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.readConflictFile(root, QStringLiteral("data.bin")));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.readConflictFile(root, QStringLiteral("gone.txt")));
    QVERIFY_THROWS_EXCEPTION(relay::ProcessError, service.saveConflictResolution(root, QStringLiteral("gone.txt"), {}, QStringLiteral("x\n")));
  }
};
int main(int argc, char** argv) {
  QCoreApplication application(argc, argv);
  // Generous on loaded CI runners; a passing wait returns immediately. A
  // Windows runner once needed 5.2 s for the 5-second default (run 48324902431).
  QTest::defaultTryTimeout.store(std::chrono::milliseconds{30000});
  GitWorkflowsTest test;
  return relay::test::execSharded(&test, argc, argv);
}
#include "tst_git_workflows.moc"
