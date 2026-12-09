#include "relay/git_service.hpp"
#include "relay/conflict_resolution.hpp"
#include "relay/process_runner.hpp"

#include <algorithm>

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSet>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStringDecoder>
#include <QUuid>
#include <QUrl>

namespace relay {
namespace {
QProcessEnvironment identityEnvironment(const Account& account) {
  QProcessEnvironment environment;
  environment.insert(QStringLiteral("GIT_EDITOR"), QStringLiteral("true"));
  environment.insert(QStringLiteral("GIT_MERGE_AUTOEDIT"), QStringLiteral("no"));
  if (!account.name.isEmpty() && !account.email.isEmpty()) {
    environment.insert(QStringLiteral("GIT_AUTHOR_NAME"), account.name);
    environment.insert(QStringLiteral("GIT_AUTHOR_EMAIL"), account.email);
    environment.insert(QStringLiteral("GIT_COMMITTER_NAME"), account.name);
    environment.insert(QStringLiteral("GIT_COMMITTER_EMAIL"), account.email);
  }
  return environment;
}
}

void GitService::readOperationState(Repository& repository) const {
  const auto& root = repository.path;
  repository.commitName = runGitOrEmpty(root, {QStringLiteral("config"), QStringLiteral("user.name")});
  repository.commitEmail = runGitOrEmpty(root, {QStringLiteral("config"), QStringLiteral("user.email")});
  repository.hasHead = !runGitOrEmpty(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"),
                                            QStringLiteral("HEAD")}).isEmpty();
  repository.historyRefState = runGit(root, {QStringLiteral("for-each-ref"), QStringLiteral("--format=%(refname) %(objectname)"),
      QStringLiteral("refs/heads/"), QStringLiteral("refs/remotes/"), QStringLiteral("refs/tags/")});
  repository.tags = runGit(root, {QStringLiteral("tag"), QStringLiteral("--list")}).split(u'\n', Qt::SkipEmptyParts);
  const auto branches = runGit(root, {QStringLiteral("for-each-ref"),
      QStringLiteral("--format=%(refname:short)%09%(symref)"), QStringLiteral("refs/remotes/")});
  for (const auto& line : branches.split(u'\n', Qt::SkipEmptyParts)) {
    const auto fields = line.split(u'\t');
    if (fields.size() < 2 || fields.at(1).isEmpty()) repository.remoteBranches.append(fields.first());
  }
  const auto stashes = runGit(root, {QStringLiteral("stash"), QStringLiteral("list"),
      QStringLiteral("-z"), QStringLiteral("--format=%H%x00%gs")}, {}, true).split(QChar{0});
  for (qsizetype index = 0; index + 1 < stashes.size(); index += 2)
    repository.stashes.append({stashes.at(index), stashes.at(index + 1)});
  // Recreated merges during --rebase-merges also have MERGE_HEAD. The
  // enclosing sequencer takes precedence for continue/abort/skip.
  for (const auto& pair : {qMakePair(QStringLiteral("rebase-merge"), QStringLiteral("rebase")),
                           qMakePair(QStringLiteral("rebase-apply"), QStringLiteral("rebase")),
                           qMakePair(QStringLiteral("MERGE_HEAD"), QStringLiteral("merge")),
                           qMakePair(QStringLiteral("REVERT_HEAD"), QStringLiteral("revert")),
                           qMakePair(QStringLiteral("CHERRY_PICK_HEAD"), QStringLiteral("cherry-pick"))}) {
    const auto path = runGit(root, {QStringLiteral("rev-parse"), QStringLiteral("--git-path"), pair.first});
    if (QFileInfo::exists(QDir(root).absoluteFilePath(path))) {
      repository.pendingOperation = pair.second;
      break;
    }
  }
  repository.conflictedFiles = runGit(root, {QStringLiteral("diff"), QStringLiteral("--name-only"),
      QStringLiteral("--diff-filter=U"), QStringLiteral("-z")}, {}, true).split(QChar{0}, Qt::SkipEmptyParts);
}

void GitService::requireIdle(const QString& repositoryPath, const bool clean) const {
  Repository state;
  state.path = repositoryPath;
  readOperationState(state);
  if (!state.pendingOperation.isEmpty() || !state.conflictedFiles.isEmpty())
    throw ProcessError(QStringLiteral("Finish or abort the current conflict resolution before starting another operation."));
  if (clean && !runGit(repositoryPath, {QStringLiteral("status"), QStringLiteral("--porcelain=v1"),
      QStringLiteral("-z"), QStringLiteral("--untracked-files=all")}).isEmpty())
    throw ProcessError(QStringLiteral("Commit or stash your changes before this operation."));
}

Repository GitService::createRepository(const QString& destinationPath) const {
  const auto path = QFileInfo(destinationPath).absoluteFilePath();
  if (QFileInfo::exists(path))
    throw ProcessError(QStringLiteral("Choose a new folder; the destination already exists."));
  const QFileInfo info(path);
  if (!info.dir().exists() || info.fileName().isEmpty())
    throw ProcessError(QStringLiteral("Choose an existing parent folder and a repository name."));
  static_cast<void>(runGitWithoutRepository({QStringLiteral("init"), QStringLiteral("--initial-branch=main"),
      QStringLiteral("--"), path}, {}, info.absolutePath()));
  return readRepository(path);
}

void GitService::setOriginRemote(const QString& root, const QString& remote, const bool replace) const {
  const QUrl url(remote);
  if (remote.isEmpty() || remote.contains(u'\n') || remote.contains(u'\r') || remote.startsWith(u'-') ||
      !url.password().isEmpty() || !url.query().isEmpty() || !url.fragment().isEmpty() ||
      (url.scheme() == QStringLiteral("ssh") && (!url.isValid() || url.host().isEmpty())) ||
      (!isSshRemote(remote) && (url.scheme() != QStringLiteral("https") || url.host().isEmpty() || !url.userInfo().isEmpty())))
    throw ProcessError(QStringLiteral("Enter an HTTPS URL without embedded credentials, or an SSH URL."));
  const auto existing = originRemoteUrl(root);
  const auto explicitPush = runGitOrEmpty(root, {QStringLiteral("config"), QStringLiteral("--get-all"), QStringLiteral("remote.origin.pushurl")});
  if (replace && !explicitPush.isEmpty())
    throw ProcessError(QStringLiteral("Origin has an explicit push URL. Update or remove remote.origin.pushurl in Git before changing the origin URL here."));
  if (!existing.isEmpty() && !replace) throw ProcessError(QStringLiteral("This repository already has an origin remote."));
  static_cast<void>(runGit(root, {QStringLiteral("remote"), existing.isEmpty() ? QStringLiteral("add") : QStringLiteral("set-url"),
      QStringLiteral("origin"), remote}));
}

namespace {
QString posixQuoted(QString value) {
  return u'\'' + value.replace(QStringLiteral("'"), QStringLiteral("'\\''")) + u'\'';
}
}  // namespace

QString GitService::branchRef(const QString& root, const QString& target) const {
  const auto ref = target.startsWith(QStringLiteral("refs/remotes/")) || target.startsWith(QStringLiteral("refs/heads/"))
      ? target : QStringLiteral("refs/heads/") + target;
  if (target.isEmpty() || target.startsWith(u'-') ||
      runGitOrEmpty(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("--quiet"),
                           ref + QStringLiteral("^{commit}")}).isEmpty())
    throw ProcessError(QStringLiteral("Choose an existing local or remote branch."));
  return ref;
}

RebasePlan GitService::planRebase(const QString& root, const QString& onto) const {
  const auto ref = branchRef(root, onto);
  const auto count = [this, &root](QStringList arguments) {
    arguments.prepend(QStringLiteral("--count"));
    arguments.prepend(QStringLiteral("rev-list"));
    return runGit(root, arguments).toInt();
  };
  const auto replayed = count({QStringLiteral("HEAD"), QStringLiteral("--not"), ref});
  const auto unpublished = count({QStringLiteral("HEAD"), QStringLiteral("--not"), ref, QStringLiteral("--remotes")});
  return {ref, replayed, replayed - unpublished};
}

QList<UnpublishedCommit> GitService::readUnpublishedCommits(const QString& root) const {
  if (runGitOrEmpty(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("--quiet"), QStringLiteral("HEAD")}).isEmpty())
    return {};
  const auto output = runGit(root, {QStringLiteral("log"), QStringLiteral("-z"), QStringLiteral("--max-count=101"),
      QStringLiteral("--format=%H%x1f%h%x1f%P%x1f%B"), QStringLiteral("HEAD"), QStringLiteral("--not"),
      QStringLiteral("--remotes"), QStringLiteral("--")}, {}, true);
  QList<UnpublishedCommit> commits;
  for (const auto& record : output.split(QChar{0}, Qt::SkipEmptyParts)) {
    const auto fields = record.split(QChar{0x1f});
    if (fields.size() < 4) continue;
    commits.append({fields.at(0).trimmed(), fields.at(1), fields.mid(3).join(QChar{0x1f}).trimmed(),
                    fields.at(2).split(u' ', Qt::SkipEmptyParts).size() > 1});
  }
  return commits;
}

void GitService::rewriteUnpublishedCommits(const QString& root, const QList<CommitRewriteStep>& steps,
                                           const Account& account) const {
  requireIdle(root, true);
  const auto unpublished = readUnpublishedCommits(root);
  if (unpublished.size() > 100) throw ProcessError(QStringLiteral("Relay rewrites at most 100 unpublished commits."));
  if (unpublished.isEmpty()) throw ProcessError(QStringLiteral("There are no unpublished commits to rewrite."));
  if (std::any_of(unpublished.cbegin(), unpublished.cend(), [](const UnpublishedCommit& commit) { return commit.merge; }))
    throw ProcessError(QStringLiteral("Unpublished merge commits cannot be squashed or reordered here."));
  // The plan must name every unpublished commit exactly once, so nothing is
  // silently dropped and nothing published is rewritten.
  QSet<QString> expected;
  for (const auto& commit : unpublished) expected.insert(commit.fullHash);
  QSet<QString> seen;
  for (const auto& step : steps) seen.insert(step.hash);
  if (steps.size() != unpublished.size() || seen != expected)
    throw ProcessError(QStringLiteral("The unpublished commits changed. Refresh and try again."));
  if (steps.first().squash) throw ProcessError(QStringLiteral("The oldest commit cannot be squashed into an earlier one."));

  const auto rewriteDirectory = QDir(root).absoluteFilePath(runGit(root, {QStringLiteral("rev-parse"),
      QStringLiteral("--git-path"), QStringLiteral("relay-rewrite")}));
  QDir(rewriteDirectory).removeRecursively();
  if (!QDir().mkpath(rewriteDirectory)) throw ProcessError(QStringLiteral("Relay could not prepare the rewrite."));
  QStringList todo;
  const auto finishGroup = [&](qsizetype start, qsizetype end) {
    bool squashed = end - start > 1;
    const auto& message = steps.at(start).message;
    if (message.trimmed().isEmpty()) {
      if (squashed) throw ProcessError(QStringLiteral("Enter a message for each squashed commit."));
      return;
    }
    const auto file = QDir(rewriteDirectory).filePath(QStringLiteral("message-%1.txt").arg(start));
    QFile output(file);
    if (!output.open(QIODevice::WriteOnly | QIODevice::Truncate) || output.write(message.toUtf8()) < 0)
      throw ProcessError(QStringLiteral("Relay could not prepare the rewrite."));
    output.close();
    todo.append(QStringLiteral("exec git commit --amend --only --allow-empty --cleanup=whitespace -F ") +
                posixQuoted(QDir::fromNativeSeparators(file)));
  };
  qsizetype groupStart = 0;
  for (qsizetype index = 0; index < steps.size(); ++index) {
    if (index > 0 && !steps.at(index).squash) {
      finishGroup(groupStart, index);
      groupStart = index;
    }
    todo.append((steps.at(index).squash ? QStringLiteral("fixup ") : QStringLiteral("pick ")) + steps.at(index).hash);
  }
  finishGroup(groupStart, steps.size());
  const auto todoFile = QDir(rewriteDirectory).filePath(QStringLiteral("todo"));
  {
    QFile output(todoFile);
    if (!output.open(QIODevice::WriteOnly | QIODevice::Truncate) || output.write((todo.join(u'\n') + u'\n').toUtf8()) < 0)
      throw ProcessError(QStringLiteral("Relay could not prepare the rewrite."));
  }
  auto environment = identityEnvironment(account);
  addSigningConfiguration(environment, account);
  // Git runs the sequence editor through its shell with the todo path appended.
  environment.insert(QStringLiteral("GIT_SEQUENCE_EDITOR"), QStringLiteral("cp ") + posixQuoted(QDir::fromNativeSeparators(todoFile)));
  const auto oldest = unpublished.last().fullHash;
  const auto base = runGitOrEmpty(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("--quiet"),
                                         oldest + QStringLiteral("^")});
  QStringList arguments{QStringLiteral("-c"), QStringLiteral("rebase.updateRefs=false"), QStringLiteral("-c"),
                        QStringLiteral("rebase.autoSquash=false"), QStringLiteral("rebase"), QStringLiteral("--interactive"),
                        QStringLiteral("--empty=keep")};
  arguments.append(base.isEmpty() ? QStringLiteral("--root") : base);
  static_cast<void>(runGit(root, arguments, environment));
  QDir(rewriteDirectory).removeRecursively();
}

void GitService::performAction(const QString& root, const RepositoryAction action,
                               const QString& target, const QStringList& paths,
                               const Account& account) const {
  const auto execute = [this, &root](QStringList arguments, const QProcessEnvironment& environment = QProcessEnvironment{}) {
    return runGit(root, arguments, environment);
  };
  const auto localRef = [&execute](const QString& branch) {
    if (branch.isEmpty() || branch.startsWith(u'-')) throw ProcessError(QStringLiteral("Choose a valid local branch."));
    const auto ref = QStringLiteral("refs/heads/") + branch;
    execute({QStringLiteral("show-ref"), QStringLiteral("--verify"), QStringLiteral("--quiet"), ref});
    return ref;
  };
  auto environment = identityEnvironment(account);
  addSigningConfiguration(environment, account);
  switch (action) {
    case RepositoryAction::createTag:
    case RepositoryAction::deleteTag: {
      requireIdle(root);
      if (target.isEmpty() || target.startsWith(u'-')) throw ProcessError(QStringLiteral("Choose a valid tag name."));
      execute({QStringLiteral("check-ref-format"), QStringLiteral("refs/tags/") + target});
      if (action == RepositoryAction::deleteTag) execute({QStringLiteral("tag"), QStringLiteral("--delete"), QStringLiteral("--"), target});
      else {
        const auto hash = assertCommitInRepository(root, paths.value(0));
        execute({QStringLiteral("tag"), target, hash});
      }
      break;
    }
    case RepositoryAction::amendMessage: {
      requireIdle(root);
      if (target.trimmed().isEmpty()) throw ProcessError(QStringLiteral("Enter a commit message."));
      const auto expected = assertCommitInRepository(root, paths.value(0));
      const auto actual = execute({QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
      if (expected != actual) throw ProcessError(QStringLiteral("Only the latest commit can be amended. Refresh and select it again."));
      if (!execute({QStringLiteral("for-each-ref"), QStringLiteral("--format=%(refname)"),
          QStringLiteral("--contains=") + actual, QStringLiteral("refs/remotes/")}).isEmpty())
        throw ProcessError(QStringLiteral("This commit is already on a remote branch and cannot be amended here."));
      execute({QStringLiteral("commit"), QStringLiteral("--amend"), QStringLiteral("--only"),
          QStringLiteral("--message"), target}, environment);
      break;
    }
    case RepositoryAction::setOrigin:
      setOriginRemote(root, target, true);
      break;
    case RepositoryAction::renameBranch:
      requireIdle(root);
      if (target.isEmpty() || target.startsWith(u'-')) throw ProcessError(QStringLiteral("Enter a valid branch name."));
      execute({QStringLiteral("check-ref-format"), QStringLiteral("refs/heads/") + target});
      execute({QStringLiteral("branch"), QStringLiteral("--move"), target});
      break;
    case RepositoryAction::deleteBranch: {
      requireIdle(root);
      const auto ref = localRef(target);
      // Git's -d can accept a branch merged only into its upstream. Require
      // containment in the current branch as well before removing its name.
      execute({QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"), ref, QStringLiteral("HEAD")});
      execute({QStringLiteral("branch"), QStringLiteral("--delete"), QStringLiteral("--"), target});
      break;
    }
    case RepositoryAction::checkoutRemote: {
      requireIdle(root);
      Repository state;
      state.path = root;
      readOperationState(state);
      if (!state.remoteBranches.contains(target)) throw ProcessError(QStringLiteral("Choose an existing remote branch."));
      const auto remotes = runGitOrEmpty(root, {QStringLiteral("remote")}).split(u'\n', Qt::SkipEmptyParts);
      QString matchedRemote;
      for (const auto& remoteName : remotes) {
        if (target.startsWith(remoteName + u'/') && remoteName.size() > matchedRemote.size()) {
          matchedRemote = remoteName;
        }
      }
      const auto name = matchedRemote.isEmpty()
          ? target.mid(target.indexOf(u'/') + 1)
          : target.mid(matchedRemote.size() + 1);
      if (name.isEmpty() || name.startsWith(u'-'))
        throw ProcessError(QStringLiteral("Choose a valid remote branch name."));
      execute({QStringLiteral("check-ref-format"), QStringLiteral("refs/heads/") + name});
      // A local branch of the same name is what the user is switching to, as
      // with Git's own guess. Its upstream is left as the user configured it.
      if (!runGitOrEmpty(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("--quiet"),
                                QStringLiteral("refs/heads/") + name}).isEmpty()) {
        execute({QStringLiteral("switch"), QStringLiteral("--no-guess"), name});
        break;
      }
      execute({QStringLiteral("switch"), QStringLiteral("--create"), name, QStringLiteral("--track"),
               QStringLiteral("refs/remotes/") + target});
      break;
    }
    case RepositoryAction::mergeBranch:
    case RepositoryAction::rebaseBranch:
    case RepositoryAction::rebasePublished: {
      requireIdle(root, true);
      if (action == RepositoryAction::mergeBranch) {
        execute({QStringLiteral("merge"), QStringLiteral("--no-edit"), branchRef(root, target)}, environment);
        break;
      }
      const auto plan = planRebase(root, target);
      // Rewriting published commits needs the explicit confirmation that
      // comes with rebasePublished; a plain rebase never does it.
      if (action == RepositoryAction::rebaseBranch && plan.published > 0)
        throw ProcessError(QStringLiteral("This would rewrite a commit already on a remote branch. Merge the branch instead."));
      execute({QStringLiteral("rebase"), QStringLiteral("--rebase-merges"), plan.onto}, environment);
      break;
    }
    case RepositoryAction::abortOperation:
    case RepositoryAction::skipOperation:
    case RepositoryAction::continueOperation: {
      Repository state;
      state.path = root;
      readOperationState(state);
      if (state.pendingOperation.isEmpty()) throw ProcessError(QStringLiteral("There is no operation to continue or abort."));
      if (action == RepositoryAction::continueOperation && !state.conflictedFiles.isEmpty())
        throw ProcessError(QStringLiteral("Resolve and mark every conflicted file before continuing."));
      if (action == RepositoryAction::skipOperation && state.pendingOperation == QStringLiteral("merge"))
        throw ProcessError(QStringLiteral("A merge cannot skip a commit. Continue or abort it."));
      execute({state.pendingOperation, action == RepositoryAction::abortOperation
          ? QStringLiteral("--abort") : (action == RepositoryAction::skipOperation ? QStringLiteral("--skip") : QStringLiteral("--continue"))}, environment);
      // Message files of a commit rewrite are needed until its rebase ends.
      if (state.pendingOperation == QStringLiteral("rebase")) {
        Repository after;
        after.path = root;
        readOperationState(after);
        if (after.pendingOperation.isEmpty())
          QDir(QDir(root).absoluteFilePath(execute({QStringLiteral("rev-parse"), QStringLiteral("--git-path"),
              QStringLiteral("relay-rewrite")}))).removeRecursively();
      }
      break;
    }
    case RepositoryAction::resolveOurs:
    case RepositoryAction::resolveTheirs:
    case RepositoryAction::markResolved: {
      Repository state;
      state.path = root;
      readOperationState(state);
      if (paths.isEmpty()) throw ProcessError(QStringLiteral("Choose a conflicted file."));
      for (const auto& path : paths) {
        if (!state.conflictedFiles.contains(path)) throw ProcessError(QStringLiteral("The selected file is no longer conflicted."));
      }
      for (const auto& path : paths) {
        if (action != RepositoryAction::markResolved) {
          const auto stage = action == RepositoryAction::resolveOurs ? QStringLiteral("2") : QStringLiteral("3");
          const auto entries = execute({QStringLiteral("ls-files"), QStringLiteral("--stage"), QStringLiteral("-z"),
              QStringLiteral("--"), path}).split(QChar{0}, Qt::SkipEmptyParts);
          bool present = false;
          for (const auto& entry : entries) {
            if (entry.section(u'\t', 1) != path) continue;
            const auto fields = entry.section(u'\t', 0, 0).split(u' ');
            if (fields.size() == 3 && fields.at(2) == stage) { present = true; break; }
          }
          if (!present) {
            execute({QStringLiteral("rm"), QStringLiteral("--force"), QStringLiteral("--"), path});
            continue;
          }
          execute({QStringLiteral("checkout"), action == RepositoryAction::resolveOurs
              ? QStringLiteral("--ours") : QStringLiteral("--theirs"), QStringLiteral("--"), path});
        }
        execute({QStringLiteral("add"), QStringLiteral("--all"), QStringLiteral("--"), path});
      }
      break;
    }
    case RepositoryAction::stash:
    case RepositoryAction::discardFiles: {
      requireIdle(root);
      if (action == RepositoryAction::discardFiles && paths.isEmpty()) throw ProcessError(QStringLiteral("Select changes to discard."));
      const auto selected = action == RepositoryAction::discardFiles ? expandedChangedPaths(root, paths) : QStringList{};
      // A tracked file replaced by a directory may contain ignored data that
      // stash -u cannot save but its reset step can delete. Refuse before writing.
      const auto indexEntries = execute({QStringLiteral("ls-files"), QStringLiteral("--stage"), QStringLiteral("-z")});
      const auto headEntries = runGitOrEmpty(root, {QStringLiteral("ls-tree"), QStringLiteral("-r"), QStringLiteral("-z"), QStringLiteral("HEAD")});
      for (const auto& entry : (indexEntries + headEntries).split(QChar{0}, Qt::SkipEmptyParts)) {
        if (entry.startsWith(QStringLiteral("160000 "))) continue;
        const auto tab = entry.indexOf(u'\t');
        if (tab < 0) continue;
        const QFileInfo info(root + u'/' + entry.mid(tab + 1));
        if (info.isDir() && !info.isSymLink())
          throw ProcessError(QStringLiteral("A tracked file was replaced by a directory. Move that directory to a safe location before stashing or discarding; it may contain ignored files that Git cannot preserve."));
      }
      const auto before = runGitOrEmpty(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("refs/stash")});
      // Do not propagate --literal-pathspecs into stash: its internal clean
      // generates magic pathspecs. No user-controlled path is passed here.
      static_cast<void>(runGit(root, {QStringLiteral("stash"), QStringLiteral("push"), QStringLiteral("--include-untracked"),
          QStringLiteral("--message"), action == RepositoryAction::discardFiles
              ? QStringLiteral("Relay: recovery snapshot before discarding selected changes (%1)").arg(QUuid::createUuid().toString(QUuid::WithoutBraces))
              : (target.isEmpty() ? QStringLiteral("Relay: work in progress") : target)}, environment, false, false));
      if (action == RepositoryAction::discardFiles) {
        const auto backup = execute({QStringLiteral("rev-parse"), QStringLiteral("refs/stash")});
        if (backup == before) throw ProcessError(QStringLiteral("No recovery snapshot was created; changes were not discarded."));
        // Restore the exact original index and working tree before changing
        // selected paths. The retained stash also contains untracked files.
        static_cast<void>(runGit(root, {QStringLiteral("stash"), QStringLiteral("apply"), QStringLiteral("--index"), backup}, {}, false, false));
        QStringList indexArgs{QStringLiteral("ls-files"), QStringLiteral("-z"), QStringLiteral("--")};
        indexArgs.append(selected);
        auto tracked = execute(indexArgs).split(QChar{0}, Qt::SkipEmptyParts);
        QStringList headArgs{QStringLiteral("ls-tree"), QStringLiteral("-r"), QStringLiteral("--name-only"),
                            QStringLiteral("-z"), QStringLiteral("HEAD"), QStringLiteral("--")};
        headArgs.append(selected);
        tracked.append(execute(headArgs).split(QChar{0}, Qt::SkipEmptyParts));
        tracked.removeDuplicates();
        if (!tracked.isEmpty()) {
          QStringList restore{QStringLiteral("restore"), QStringLiteral("--source=HEAD"), QStringLiteral("--staged"),
                              QStringLiteral("--worktree"), QStringLiteral("--")};
          restore.append(tracked);
          execute(restore);
        }
        QStringList clean{QStringLiteral("clean"), QStringLiteral("--force"), QStringLiteral("--")};
        clean.append(selected);
        execute(clean);
      }
      break;
    }
    case RepositoryAction::applyStash:
    case RepositoryAction::dropStash: {
      requireIdle(root, action == RepositoryAction::applyStash);
      Repository state;
      state.path = root;
      readOperationState(state);
      qsizetype index = -1;
      for (qsizetype i = 0; i < state.stashes.size(); ++i) if (state.stashes.at(i).hash == target) { index = i; break; }
      if (index < 0) throw ProcessError(QStringLiteral("That stash no longer exists. Refresh and choose it again."));
      // Apply keeps the stash as a recovery copy, even after a successful apply.
      QStringList arguments{QStringLiteral("stash"), action == RepositoryAction::applyStash
          ? QStringLiteral("apply") : QStringLiteral("drop")};
      if (action == RepositoryAction::applyStash) arguments.append(QStringLiteral("--index"));
      arguments.append(QStringLiteral("stash@{%1}").arg(index));
      static_cast<void>(runGit(root, arguments, {}, false, false));
      break;
    }
    case RepositoryAction::revertCommit:
    case RepositoryAction::cherryPick: {
      requireIdle(root, true);
      // Validate the whole selection before Git can apply its first commit.
      // One invocation preserves Git's sequencer across conflicts, including
      // aborting back to the original HEAD after earlier picks succeeded.
      const auto requested = action == RepositoryAction::cherryPick && !paths.isEmpty()
          ? paths : QStringList{target};
      if (requested.size() > 200)
        throw ProcessError(QStringLiteral("Select at most 200 commits to cherry-pick at once."));
      QStringList hashes;
      bool hasMerge = false;
      for (const auto& value : requested) {
        const auto hash = assertCommitInRepository(root, value);
        if (hashes.contains(hash)) throw ProcessError(QStringLiteral("Select each commit only once."));
        hasMerge = hasMerge || readCommitDetail(root, hash).isMerge;
        hashes.append(hash);
      }
      QStringList arguments{action == RepositoryAction::revertCommit ? QStringLiteral("revert") : QStringLiteral("cherry-pick"),
                            QStringLiteral("--no-edit")};
      if (hasMerge) arguments.append({QStringLiteral("--mainline"), QStringLiteral("1")});
      arguments.append(hashes);
      execute(arguments, environment);
      break;
    }
    case RepositoryAction::undoCommit: {
      requireIdle(root, true);
      const auto hash = execute({QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
      if (!target.isEmpty() && hash != target) throw ProcessError(QStringLiteral("The latest commit changed. Refresh before undoing it."));
      if (!execute({QStringLiteral("for-each-ref"), QStringLiteral("--format=%(refname)"),
          QStringLiteral("--contains=") + hash, QStringLiteral("refs/remotes/")}).isEmpty())
        throw ProcessError(QStringLiteral("This commit is already on a remote branch. Revert it instead."));
      const auto parents = execute({QStringLiteral("show"), QStringLiteral("--no-patch"), QStringLiteral("--format=%P"), hash}).split(u' ', Qt::SkipEmptyParts);
      if (parents.size() > 1) throw ProcessError(QStringLiteral("Undo is not available for a merge commit. Use Revert for this commit."));
      if (execute({QStringLiteral("branch"), QStringLiteral("--show-current")}).isEmpty())
        throw ProcessError(QStringLiteral("Switch to a branch before undoing a commit."));
      if (parents.isEmpty()) execute({QStringLiteral("update-ref"), QStringLiteral("-d"), QStringLiteral("HEAD"), hash});
      else execute({QStringLiteral("reset"), QStringLiteral("--mixed"), parents.first()});
      break;
    }
  }
}
QByteArray GitService::readConflictedText(const QString& root, const QString& path) const {
  Repository state;
  state.path = root;
  readOperationState(state);
  if (!state.conflictedFiles.contains(path)) throw ProcessError(QStringLiteral("The selected file is no longer conflicted."));
  // Both sides must be regular files; deletions, symbolic links and
  // submodules are resolved by choosing a whole version.
  const auto entries = runGit(root, {QStringLiteral("ls-files"), QStringLiteral("--stage"), QStringLiteral("-z"),
      QStringLiteral("--"), path}).split(QChar{0}, Qt::SkipEmptyParts);
  QSet<QString> regular;
  for (const auto& entry : entries) {
    if (entry.section(u'\t', 1) != path) continue;
    const auto fields = entry.section(u'\t', 0, 0).split(u' ');
    if (fields.size() == 3 && (fields.at(0) == QStringLiteral("100644") || fields.at(0) == QStringLiteral("100755")))
      regular.insert(fields.at(2));
  }
  if (!regular.contains(QStringLiteral("2")) || !regular.contains(QStringLiteral("3")))
    throw ProcessError(QStringLiteral("One side deleted this file or it is not a regular file. Choose a whole version instead."));
  const QFileInfo info(QDir(root).absoluteFilePath(path));
  const auto canonicalRoot = QFileInfo(root).canonicalFilePath();
  if (info.isSymLink() || !info.isFile() || !info.canonicalFilePath().startsWith(canonicalRoot + u'/'))
    throw ProcessError(QStringLiteral("The conflicted file is missing or is not a regular file. Choose a whole version instead."));
  if (info.size() > 2 * 1024 * 1024)
    throw ProcessError(QStringLiteral("This file is larger than 2 MiB. Edit it in your editor or choose a whole version."));
  QFile file(info.absoluteFilePath());
  if (!file.open(QIODevice::ReadOnly)) throw ProcessError(QStringLiteral("The conflicted file cannot be read."));
  return file.readAll();
}

ConflictFile GitService::readConflictFile(const QString& root, const QString& path) const {
  const auto bytes = readConflictedText(root, path);
  if (bytes.contains('\0'))
    throw ProcessError(QStringLiteral("This file is binary. Choose a whole version instead."));
  // Keep a byte order mark as U+FEFF so that saving writes it back, and use
  // Stateless mode so truncated multi-byte sequences at EOF set hasError().
  QStringDecoder decoder(QStringConverter::Utf8,
                         QStringConverter::Flag::ConvertInitialBom | QStringConverter::Flag::Stateless);
  const QString text = decoder.decode(bytes);
  if (decoder.hasError())
    throw ProcessError(QStringLiteral("This file is not UTF-8 text. Edit it in your editor or choose a whole version."));
  auto segments = parseConflictMarkers(text);
  if (!segments)
    throw ProcessError(QStringLiteral("The conflict markers in this file are incomplete. Edit it in your editor."));
  return {path, std::move(*segments),
          QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex())};
}

void GitService::saveConflictResolution(const QString& root, const QString& path, const QString& expectedHash,
                                        const QString& content) const {
  const auto bytes = readConflictedText(root, path);
  if (QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()) != expectedHash)
    throw ProcessError(QStringLiteral("The file changed after it was opened. Open it again to see the current content."));
  const auto segments = parseConflictMarkers(content);
  if (!segments || conflictCount(*segments) > 0)
    throw ProcessError(QStringLiteral("The result still contains conflict markers. Decide every conflict first."));
  const auto target = QDir(root).absoluteFilePath(path);
  const auto permissions = QFile::permissions(target);
  QSaveFile file(target);
  if (!file.open(QIODevice::WriteOnly)) throw ProcessError(QStringLiteral("The conflicted file cannot be written."));
  const auto encoded = content.toUtf8();
  // Keep an executable bit; failing to copy permissions is not fatal.
  static_cast<void>(file.setPermissions(permissions));
  if (file.write(encoded) != encoded.size() || !file.commit())
    throw ProcessError(QStringLiteral("The conflicted file cannot be written."));
  static_cast<void>(runGit(root, {QStringLiteral("add"), QStringLiteral("--"), path}));
}

}  // namespace relay
