#include "relay/main_window.hpp"
#include "relay/conflict_resolver_dialog.hpp"
#include "relay/relay_controller.hpp"
#include "relay/github_api.hpp"
#include "relay/list_models.hpp"

#include <QAction>
#include <QComboBox>
#include <QCheckBox>
#include <QFormLayout>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QVBoxLayout>
#include <algorithm>

namespace relay {
namespace {
bool confirm(QWidget* parent, const QString& title, const QString& text) {
  QMessageBox dialog(QMessageBox::Question, title, text, QMessageBox::Ok | QMessageBox::Cancel, parent);
  dialog.setTextFormat(Qt::PlainText);
  dialog.setDefaultButton(QMessageBox::Cancel);
  return dialog.exec() == QMessageBox::Ok;
}

// Names Git's "ours" (stage 2) and "theirs" (stage 3) by where each version
// comes from. A rebase swaps them: HEAD is the branch being rebased onto.
std::pair<QString, QString> conflictSideLabels(const Repository& repository) {
  const auto current = repository.branch.isEmpty() || repository.branch == QStringLiteral("detached HEAD")
      ? MainWindow::tr("Use the current branch's version")
      : MainWindow::tr("Use the version from %1").arg(repository.branch);
  const auto& operation = repository.pendingOperation;
  if (operation == QStringLiteral("rebase"))
    return {MainWindow::tr("Use the version from the branch rebased onto"), MainWindow::tr("Use the version from the reapplied commit")};
  if (operation == QStringLiteral("cherry-pick")) return {current, MainWindow::tr("Use the version from the cherry-picked commit")};
  if (operation == QStringLiteral("revert")) return {current, MainWindow::tr("Use the version with the commit reverted")};
  return {current, MainWindow::tr("Use the version from the merged branch")};
}
}

void MainWindow::buildWorkflowMenus(QMenu* file, QMenu* repositoryMenu) {
  auto* create = new QAction(tr("New Repository…"), this);
  create->setObjectName(QStringLiteral("createRepositoryAction"));
  file->insertAction(openAction_, create);
  connect(create, &QAction::triggered, this, [this] {
    const auto parent = QFileDialog::getExistingDirectory(this, tr("Choose a parent folder"));
    if (parent.isEmpty()) return;
    bool accepted = false;
    const auto name = QInputDialog::getText(this, tr("New Repository"), tr("Repository name"), QLineEdit::Normal, {}, &accepted).trimmed();
    if (!accepted || name.isEmpty()) return;
    if (name == QStringLiteral(".") || name == QStringLiteral("..") || name.contains(u'/') || name.contains(u'\\') || name.contains(u':')) {
      showNotice(tr("Enter a folder name without path separators."), true);
      return;
    }
    controller_->createLocalRepository(QDir(parent).filePath(name));
  });
  const auto add = [this, repositoryMenu](const QString& text, const QString& name,
                                         const QString& rule, auto callback) {
    auto* action = repositoryMenu->addAction(text, this, callback);
    action->setObjectName(name);
    action->setProperty("workflowRule", rule);
    action->setEnabled(false);
    workflowActions_.append(action);
    return action;
  };
  const auto branchOperation = [this](RepositoryAction action, const QString& title, bool remote = false) {
    if (!repository_ || !busyOperations_.isEmpty()) return;
    auto choices = remote ? repository_->remoteBranches : repository_->branches;
    if (!remote) choices.removeAll(repository_->branch);
    if (action == RepositoryAction::mergeBranch || action == RepositoryAction::rebaseBranch)
      for (const auto& branch : repository_->remoteBranches) choices.append(QStringLiteral("[remote] ") + branch);
    if (choices.isEmpty()) { showNotice(tr("There are no other branches to choose from.")); return; }
    bool accepted = false;
    auto target = QInputDialog::getItem(this, title, tr("Branch"), choices, 0, false, &accepted);
    if (!accepted) return;
    if (target.startsWith(QStringLiteral("[remote] "))) target = QStringLiteral("refs/remotes/") + target.mid(9);
    if (action == RepositoryAction::deleteBranch && !confirm(this, title,
        tr("Delete local branch %1? Relay only deletes branches already merged into the current branch.").arg(target))) return;
    // Rebase asks first what it would replay, so published commits get a warning.
    if (action == RepositoryAction::rebaseBranch) { controller_->planRebase(target); return; }
    controller_->executeRepositoryAction(action, target);
  };
  openEditorAction_ = add(tr("Open in editor"), QStringLiteral("openEditorAction"), QStringLiteral("open"),
      [this] { controller_->openRepositoryIn(ExternalTarget::editor); });
  openEditorAction_->setShortcut(QKeySequence(tr("Ctrl+Shift+A")));
#ifdef Q_OS_MACOS
  // Avoid Cmd+` which macOS reserves for cycling application windows.
  add(tr("Open in Terminal"), QStringLiteral("openTerminalAction"), QStringLiteral("open"),
      [this] { controller_->openRepositoryIn(ExternalTarget::terminal); })->setShortcut(QKeySequence(tr("Ctrl+Shift+T")));
#else
  add(tr("Open in Terminal"), QStringLiteral("openTerminalAction"), QStringLiteral("open"),
      [this] { controller_->openRepositoryIn(ExternalTarget::terminal); })->setShortcut(QKeySequence(tr("Ctrl+`")));
#endif
#if defined(Q_OS_MACOS)
  const auto showText = tr("Show in Finder");
#elif defined(Q_OS_WIN)
  const auto showText = tr("Show in Explorer");
#else
  const auto showText = tr("Show in file manager");
#endif
  add(showText, QStringLiteral("showInFileManagerAction"), QStringLiteral("open"),
      [this] { controller_->openRepositoryIn(ExternalTarget::fileManager); })->setShortcut(QKeySequence(tr("Ctrl+Shift+F")));
  repositoryMenu->addSeparator();
  add(tr("Publish repository…"), QStringLiteral("publishRepositoryAction"), QStringLiteral("publish"), [this] { showPublishDialog(); });
  add(tr("Create or open pull request"), QStringLiteral("pullRequestAction"), QStringLiteral("pullRequest"),
      [this] { requestPullRequest(); });
  add(tr("Origin remote URL…"), QStringLiteral("originRemoteAction"), QStringLiteral("idle"), [this] {
    if (!repository_) return;
    const auto path = repository_->path;
    const auto existingRemote = repository_->remote;
    bool accepted = false;
    const auto remote = QInputDialog::getText(this, tr("Origin remote"), tr("HTTPS or SSH URL"),
        QLineEdit::Normal, existingRemote, &accepted).trimmed();
    if (!accepted || remote.isEmpty() || !repository_ || repository_->path != path) return;
    if (existingRemote.isEmpty() || confirm(this, tr("Change origin"), tr("Use this URL for future fetches and pushes?"))) {
      if (repository_ && repository_->path == path)
        controller_->executeRepositoryAction(RepositoryAction::setOrigin, remote);
    }
  });
  add(tr("Rename current branch…"), QStringLiteral("renameBranchAction"), QStringLiteral("idle"), [this] {
    if (!repository_) return;
    const auto path = repository_->path;
    bool accepted = false;
    const auto name = QInputDialog::getText(this, tr("Rename branch"), tr("New name"),
        QLineEdit::Normal, repository_->branch, &accepted).trimmed();
    if (accepted && !name.isEmpty() && repository_ && repository_->path == path)
      controller_->executeRepositoryAction(RepositoryAction::renameBranch, name);
  });
  add(tr("Delete merged branch…"), QStringLiteral("deleteBranchAction"), QStringLiteral("head"),
      [branchOperation] { branchOperation(RepositoryAction::deleteBranch, tr("Delete branch")); });
  add(tr("Check out remote branch…"), QStringLiteral("checkoutRemoteAction"), QStringLiteral("idle"),
      [branchOperation] { branchOperation(RepositoryAction::checkoutRemote, tr("Check out remote branch"), true); });
  add(tr("Delete branch on origin…"), QStringLiteral("deleteOriginBranchAction"), QStringLiteral("originBranches"),
      [this] { confirmDeleteOriginBranch(); });
  add(tr("Compare branches…"), QStringLiteral("compareBranchesAction"), QStringLiteral("head"),
      [this] { showCompareDialog(); });
  add(tr("Merge into current branch…"), QStringLiteral("mergeBranchAction"), QStringLiteral("head"),
      [branchOperation] { branchOperation(RepositoryAction::mergeBranch, tr("Merge into current branch")); });
  add(tr("Rebase current branch…"), QStringLiteral("rebaseBranchAction"), QStringLiteral("head"),
      [branchOperation] { branchOperation(RepositoryAction::rebaseBranch, tr("Rebase current branch")); });
  repositoryMenu->addSeparator();
  add(tr("Stash all changes…"), QStringLiteral("stashAction"), QStringLiteral("changes"), [this] {
    bool accepted = false;
    const auto message = QInputDialog::getText(this, tr("Stash changes"),
        tr("Description (tracked and untracked changes will be saved)"), QLineEdit::Normal, {}, &accepted);
    if (accepted) controller_->executeRepositoryAction(RepositoryAction::stash, message);
  });
  add(tr("Saved stashes…"), QStringLiteral("stashesAction"), QStringLiteral("stashes"), [this] { showStashes(); });
  add(tr("Discard selected changes…"), QStringLiteral("discardAction"), QStringLiteral("changes"), [this] {
    if (!repository_) return;
    const auto path = repository_->path;
    const auto paths = changedFileModel_->checkedPaths();
    if (paths.isEmpty()) { showNotice(tr("Select changed files first.")); return; }
    if (confirm(this, tr("Discard selected changes"),
        tr("Discard changes in %1 selected file(s)? A full recovery snapshot, including other current changes, will remain under Repository → Saved stashes.").arg(paths.size())) &&
        repository_ && repository_->path == path)
      controller_->executeRepositoryAction(RepositoryAction::discardFiles, {}, paths);
  });
  repositoryMenu->addSeparator();
  add(tr("Squash and reorder commits…"), QStringLiteral("rewriteCommitsAction"), QStringLiteral("head"),
      [this] { controller_->requestUnpublishedCommits(); });
  add(tr("Undo latest unpushed commit…"), QStringLiteral("undoCommitAction"), QStringLiteral("head"), [this] {
    if (!repository_ || repository_->history.isEmpty()) return;
    const auto hash = repository_->history.first().fullHash;
    if (confirm(this, tr("Undo latest commit"), tr("Move the latest commit back into Changes? File contents will be preserved. Commits known to remote branches cannot be undone.")))
      controller_->executeRepositoryAction(RepositoryAction::undoCommit, hash);
  });
  add(tr("Edit latest commit message…"), QStringLiteral("amendMessageAction"), QStringLiteral("latest"), [this] {
    if (!commitDetail_) return;
    const auto hash = currentCommitHash();
    bool accepted = false;
    const auto message = QInputDialog::getMultiLineText(this, tr("Edit latest commit message"),
        tr("Message (the commit must not be published)"), commitDetail_->title + QStringLiteral("\n\n") + commitDetail_->body, &accepted);
    if (accepted && !message.trimmed().isEmpty()) controller_->executeRepositoryAction(RepositoryAction::amendMessage, message, {hash});
  });
  add(tr("Create tag on selected commit…"), QStringLiteral("createTagAction"), QStringLiteral("commit"), [this] {
    if (!commitDetail_) return;
    const auto hash = currentCommitHash();
    bool accepted = false;
    const auto name = QInputDialog::getText(this, tr("Create local tag"), tr("Tag name"), QLineEdit::Normal, {}, &accepted).trimmed();
    if (accepted && !name.isEmpty()) controller_->executeRepositoryAction(RepositoryAction::createTag, name, {hash});
  });
  add(tr("Delete local tag…"), QStringLiteral("deleteTagAction"), QStringLiteral("tags"), [this] {
    if (!repository_ || repository_->tags.isEmpty()) return;
    bool accepted = false;
    const auto tag = QInputDialog::getItem(this, tr("Delete local tag"), tr("Tag"), repository_->tags, 0, false, &accepted);
    if (accepted && confirm(this, tr("Delete local tag"), tr("Delete tag %1 from this local repository? The remote tag will remain unchanged.").arg(tag)))
      controller_->executeRepositoryAction(RepositoryAction::deleteTag, tag);
  });
  add(tr("Push tag to origin…"), QStringLiteral("pushTagAction"), QStringLiteral("originTags"), [this] {
    if (!repository_ || repository_->tags.isEmpty()) return;
    bool accepted = false;
    const auto tag = QInputDialog::getItem(this, tr("Push tag to origin"), tr("Tag"), repository_->tags,
                                           int(repository_->tags.size()) - 1, false, &accepted);
    if (accepted) controller_->pushOriginTag(currentAccountId(), tag);
  });
  add(tr("Delete tag on origin…"), QStringLiteral("deleteOriginTagAction"), QStringLiteral("origin"),
      [this] { controller_->listOriginTags(currentAccountId()); });
  add(tr("Revert selected commit…"), QStringLiteral("revertCommitAction"), QStringLiteral("commit"), [this] {
    if (!commitDetail_) return;
    const auto hash = currentCommitHash();
    if (confirm(this, tr("Revert commit"), tr("Create a new commit that reverses “%1”? Merge commits are reversed against their first parent.").arg(commitDetail_->title)))
      controller_->executeRepositoryAction(RepositoryAction::revertCommit, hash);
  });
  add(tr("Cherry-pick selected commits…"), QStringLiteral("cherryPickAction"), QStringLiteral("commit"), [this] {
    if (!repository_) return;
    auto rows = historyList_->selectionModel()->selectedRows();
    std::sort(rows.begin(), rows.end(), [](const auto& left, const auto& right) { return left.row() > right.row(); });
    QStringList hashes;
    QStringList titles;
    for (const auto& row : rows) {
      if (const auto* commit = historyModel_->commitAt(row.row())) {
        hashes.append(commit->fullHash);
        titles.append(commit->fullHash.left(8) + QStringLiteral("  ") + commit->title);
      }
    }
    if (hashes.isEmpty()) return;
    if (hashes.size() > 200) { showNotice(tr("Select at most 200 commits at once."), true); return; }
    if (confirm(this, tr("Cherry-pick commits"),
        tr("Apply %1 selected commit(s) to %2 in the following order? For merge commits, changes are taken against the first parent.\n\n%3")
          .arg(hashes.size()).arg(repository_->branch, titles.join(u'\n'))))
      controller_->executeRepositoryAction(RepositoryAction::cherryPick, {}, hashes);
  });
  add(tr("Resolve conflicts / continue…"), QStringLiteral("conflictsAction"), QStringLiteral("conflict"), [this] { showConflicts(); });
  connect(repositoryMenu, &QMenu::aboutToShow, this, &MainWindow::updateWorkflowActions);
}

void MainWindow::updateWorkflowActions() {
  const bool available = repository_ && busyOperations_.isEmpty();
  const bool pending = repository_ && (!repository_->pendingOperation.isEmpty() || !repository_->conflictedFiles.isEmpty());
  for (auto* action : workflowActions_) {
    const auto rule = action->property("workflowRule").toString();
    bool enabled = available && !pending;
    if (rule == QStringLiteral("conflict")) enabled = available && pending;
    else if (rule == QStringLiteral("open")) enabled = repository_.has_value();
    else if (rule == QStringLiteral("publish")) enabled = enabled && repository_->remote.isEmpty() && repository_->hasHead && !currentAccountId().isEmpty();
    else if (rule == QStringLiteral("head")) enabled = enabled && repository_->hasHead;
    else if (rule == QStringLiteral("changes")) enabled = enabled && repository_->hasHead && !repository_->files.isEmpty();
    else if (rule == QStringLiteral("stashes")) enabled = enabled && !repository_->stashes.isEmpty();
    else if (rule == QStringLiteral("commit")) enabled = enabled && commitDetail_.has_value();
    else if (rule == QStringLiteral("latest")) enabled = enabled && commitDetail_ && !repository_->history.isEmpty() && commitDetail_->fullHash == repository_->history.first().fullHash;
    else if (rule == QStringLiteral("pullRequest")) enabled = available && repository_->hasHead &&
        GitHubApi::repositoryFromRemote(repository_->remote).has_value();
    else if (rule == QStringLiteral("originBranches")) enabled = enabled && !repository_->remote.isEmpty() &&
        std::any_of(repository_->remoteBranches.cbegin(), repository_->remoteBranches.cend(),
                    [](const QString& branch) { return branch.startsWith(QStringLiteral("origin/")); });
    else if (rule == QStringLiteral("origin")) enabled = enabled && !repository_->remote.isEmpty();
    else if (rule == QStringLiteral("originTags")) enabled = enabled && !repository_->remote.isEmpty() && !repository_->tags.isEmpty();
    else if (rule == QStringLiteral("tags")) enabled = enabled && !repository_->tags.isEmpty();
    action->setEnabled(enabled);
  }
  if (conflictButton_) {
    conflictButton_->setVisible(pending);
    conflictButton_->setEnabled(available);
    if (pending) conflictButton_->setText(repository_->conflictedFiles.isEmpty()
        ? tr("%1 is ready to continue — review and finish").arg(repository_->pendingOperation)
        : tr("%1 conflicted file(s) — resolve conflicts").arg(repository_->conflictedFiles.size()));
  }
}

void MainWindow::showPublishDialog() {
  if (!repository_ || !repository_->remote.isEmpty()) return;
  if (currentAccountId().isEmpty() || !repository_->hasHead) {
    showNotice(tr("Select a GitHub account and create an initial commit before publishing."), true);
    return;
  }
  QDialog dialog(this);
  dialog.setWindowTitle(tr("Publish repository to GitHub"));
  auto* layout = new QVBoxLayout(&dialog);
  const auto identity = controller_->commitIdentity();
  const auto publishingPath = repository_->path;
  auto* explanation = new QLabel(tr("Create a GitHub repository under @%1 and push the current branch and its history.").arg(identity.handle), &dialog);
  explanation->setTextFormat(Qt::PlainText);
  explanation->setWordWrap(true);
  layout->addWidget(explanation);
  auto* form = new QFormLayout;
  auto* name = new QLineEdit(repository_->name, &dialog);
  auto* description = new QLineEdit(&dialog);
  description->setMaxLength(350);
  auto* privateRepository = new QCheckBox(tr("Keep this repository private"), &dialog);
  privateRepository->setChecked(true);
  form->addRow(tr("Name"), name);
  form->addRow(tr("Description"), description);
  form->addRow(privateRepository);
  layout->addLayout(form);
  auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, &dialog);
  auto* publish = buttons->addButton(tr("Publish repository"), QDialogButtonBox::AcceptRole);
  publish->setDefault(false);
  buttons->button(QDialogButtonBox::Cancel)->setDefault(true);
  layout->addWidget(buttons);
  connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
  connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
  if (dialog.exec() == QDialog::Accepted && repository_ && repository_->path == publishingPath)
    controller_->publishRepository(name->text().trimmed(), description->text().trimmed(), privateRepository->isChecked(), identity.id);
}

void MainWindow::showStashes() {
  if (!repository_ || repository_->stashes.isEmpty()) return;
  const auto entries = repository_->stashes;
  QDialog dialog(this);
  dialog.setWindowTitle(tr("Saved stashes"));
  dialog.resize(620, 200);
  auto* layout = new QVBoxLayout(&dialog);
  auto* explanation = new QLabel(tr("Apply restores a stash and keeps its backup. Delete permanently removes the selected backup."), &dialog);
  explanation->setWordWrap(true);
  layout->addWidget(explanation);
  auto* picker = new QComboBox(&dialog);
  picker->setAccessibleName(tr("Saved stash"));
  for (const auto& stash : entries) picker->addItem(stash.description, stash.hash);
  layout->addWidget(picker);
  auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
  auto* apply = buttons->addButton(tr("Apply stash"), QDialogButtonBox::ActionRole);
  auto* drop = buttons->addButton(tr("Delete stash…"), QDialogButtonBox::ActionRole);
  layout->addWidget(buttons);
  connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
  connect(apply, &QPushButton::clicked, &dialog, [this, &dialog, picker] {
    controller_->executeRepositoryAction(RepositoryAction::applyStash, picker->currentData().toString());
    dialog.accept();
  });
  connect(drop, &QPushButton::clicked, &dialog, [this, &dialog, picker] {
    if (!confirm(&dialog, tr("Delete stash"), tr("Permanently delete this stash? This removes its recovery copy."))) return;
    controller_->executeRepositoryAction(RepositoryAction::dropStash, picker->currentData().toString());
    dialog.accept();
  });
  dialog.exec();
}

void MainWindow::showConflicts() {
  if (!repository_) return;
  const auto path = repository_->path;
  QDialog dialog(this);
  dialog.setObjectName(QStringLiteral("conflictsDialog"));
  dialog.setWindowTitle(tr("Resolve conflicts"));
  dialog.resize(640, 300);
  auto* layout = new QVBoxLayout(&dialog);
  auto* explanation = new QLabel(tr("Edit conflicting files in your editor, save them, then mark them resolved. You can also replace a whole file with one of the two versions."), &dialog);
  explanation->setWordWrap(true);
  layout->addWidget(explanation);
  auto* picker = new QComboBox(&dialog);
  picker->setAccessibleName(tr("Conflicted file"));
  layout->addWidget(picker);
  auto* ours = new QPushButton(&dialog);
  ours->setObjectName(QStringLiteral("conflictOursButton"));
  auto* theirs = new QPushButton(&dialog);
  theirs->setObjectName(QStringLiteral("conflictTheirsButton"));
  auto* resolved = new QPushButton(tr("Mark resolved after editing"), &dialog);
  auto* lines = new QPushButton(tr("Resolve line by line…"), &dialog);
  lines->setObjectName(QStringLiteral("resolveLinesButton"));
  layout->addWidget(lines);
  layout->addWidget(ours);
  layout->addWidget(theirs);
  layout->addWidget(resolved);
  auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
  auto* finish = buttons->addButton(tr("Continue operation"), QDialogButtonBox::ActionRole);
  auto* abort = buttons->addButton(tr("Abort operation…"), QDialogButtonBox::ActionRole);
  auto* skip = buttons->addButton(tr("Skip commit…"), QDialogButtonBox::ActionRole);
  layout->addWidget(buttons);
  const auto update = [picker, lines, ours, theirs, resolved, finish, abort, skip](const Repository& repository, bool busy) {
    const auto previous = picker->currentText();
    picker->clear();
    picker->addItems(repository.conflictedFiles);
    if (repository.conflictedFiles.contains(previous)) picker->setCurrentText(previous);
    const auto [oursLabel, theirsLabel] = conflictSideLabels(repository);
    ours->setText(oursLabel);
    theirs->setText(theirsLabel);
    ours->setEnabled(!busy && !repository.conflictedFiles.isEmpty());
    theirs->setEnabled(ours->isEnabled());
    resolved->setEnabled(ours->isEnabled());
    lines->setEnabled(ours->isEnabled());
    finish->setEnabled(!busy && repository.conflictedFiles.isEmpty() && !repository.pendingOperation.isEmpty());
    abort->setEnabled(!busy && !repository.pendingOperation.isEmpty());
    skip->setEnabled(!busy && !repository.pendingOperation.isEmpty() && repository.pendingOperation != QStringLiteral("merge"));
  };
  auto* error = new QLabel(&dialog);
  error->setObjectName(QStringLiteral("conflictError"));
  error->setTextFormat(Qt::PlainText);
  error->setWordWrap(true);
  error->setProperty("role", QStringLiteral("error"));
  layout->addWidget(error);
  connect(controller_, &RelayController::operationFailed, &dialog, [error](const QString& operation, const QString& message) {
    if (operation == QStringLiteral("repository-action")) error->setText(message);
  });
  connect(controller_, &RelayController::busyChanged, &dialog, [error](const QString& operation, bool busy) {
    if (operation == QStringLiteral("repository-action") && busy) error->clear();
  });
  update(*repository_, !busyOperations_.isEmpty());
  connect(controller_, &RelayController::currentRepositoryChanged, &dialog,
      [&dialog, path, update](const Repository& repository) {
        if (repository.path != path || (repository.conflictedFiles.isEmpty() && repository.pendingOperation.isEmpty())) { dialog.accept(); return; }
        update(repository, true);
      });
  connect(controller_, &RelayController::busyChanged, &dialog, [this, update](const QString&, bool) {
    if (repository_) update(*repository_, !busyOperations_.isEmpty());
  });
  connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
  const auto resolve = [this, &dialog, picker](RepositoryAction action) {
    const auto file = picker->currentText();
    if (file.isEmpty()) return;
    if (action != RepositoryAction::markResolved && !confirm(&dialog, tr("Resolve file"),
        tr("Replace the whole file with this version? If that version deletes the file, the file will be removed."))) return;
    controller_->executeRepositoryAction(action, {}, {file});
  };
  connect(lines, &QPushButton::clicked, &dialog, [this, &dialog, picker, path] {
    const auto file = picker->currentText();
    if (file.isEmpty() || !repository_) return;
    ConflictResolverDialog resolver(file, &dialog);
    resolver.setRepository(*repository_);
    resolver.setCodeFontSize(appState_.preferences.diffFontSize);
    resolver.setBusy(!busyOperations_.isEmpty());
    connect(controller_, &RelayController::conflictFileReady, &resolver,
        [&resolver, path](const QString& repositoryPath, const ConflictFile& conflict) {
          if (repositoryPath == path) resolver.setFile(conflict);
        });
    connect(controller_, &RelayController::operationFailed, &resolver, [&resolver](const QString& operation, const QString& message) {
      if (operation == QStringLiteral("conflict-file") || operation == QStringLiteral("repository-action")) resolver.showError(message);
    });
    connect(controller_, &RelayController::currentRepositoryChanged, &resolver, [&resolver, path](const Repository& repository) {
      if (repository.path != path) resolver.QDialog::reject();
      else resolver.setRepository(repository);
    });
    connect(controller_, &RelayController::repositoryClosed, &resolver, [&resolver] { resolver.QDialog::reject(); });
    connect(controller_, &RelayController::busyChanged, &resolver, [this, &resolver](const QString&, bool) {
      resolver.setBusy(!busyOperations_.isEmpty());
    });
    connect(&resolver, &ConflictResolverDialog::saveRequested, controller_, &RelayController::saveConflictResolution);
    controller_->requestConflictFile(file);
    resolver.exec();
  });
  connect(ours, &QPushButton::clicked, &dialog, [resolve] { resolve(RepositoryAction::resolveOurs); });
  connect(theirs, &QPushButton::clicked, &dialog, [resolve] { resolve(RepositoryAction::resolveTheirs); });
  connect(resolved, &QPushButton::clicked, &dialog, [resolve] { resolve(RepositoryAction::markResolved); });
  connect(finish, &QPushButton::clicked, &dialog, [this] { controller_->executeRepositoryAction(RepositoryAction::continueOperation); });
  connect(controller_, &RelayController::repositoryClosed, &dialog, &QDialog::reject);
  connect(skip, &QPushButton::clicked, &dialog, [this, &dialog] {
    if (confirm(&dialog, tr("Skip commit"), tr("Skip this commit and discard its current conflict resolutions?")))
      controller_->executeRepositoryAction(RepositoryAction::skipOperation);
  });
  connect(abort, &QPushButton::clicked, &dialog, [this, &dialog] {
    if (confirm(&dialog, tr("Abort operation"), tr("Abort this operation and discard its conflict resolutions?")))
      controller_->executeRepositoryAction(RepositoryAction::abortOperation);
  });
  dialog.exec();
}
}  // namespace relay
