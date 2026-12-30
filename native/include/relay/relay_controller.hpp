#pragma once

#include "relay/domain.hpp"
#include "relay/github_api.hpp"
#include "relay/external_apps.hpp"

#include <QFutureWatcher>
#include <QException>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QThreadPool>
#include <QtConcurrentRun>

#include <atomic>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>

namespace relay {

class ForgeService;
class CredentialStore;
class AvatarCache;
class GitHubAuth;
class GitService;
class RelayStore;
class SshService;

struct RelayControllerConfig {
  QString storeFile;
  QString sourceRoot;
  QString resourcesRoot;
  QString applicationDirectory;
  bool packaged{};
  bool synchronizeAccountsOnStart{true};
  std::shared_ptr<ForgeService> forgeService;
  std::shared_ptr<CredentialStore> credentialStore;

  // Optional deterministic gate for integration tests and diagnostics. It is
  // called on the worker thread immediately before an operation starts.
  std::function<void(const QString& operation, const QString& key)> operationGate;
};

struct RepositoryScanResult {
  QString folderPath;
  qsizetype found{};
  qsizetype readable{};
  qsizetype added{};
};

class RelayController final : public QObject {
  Q_OBJECT

 public:
  explicit RelayController(RelayControllerConfig config = {}, QObject* parent = nullptr);
  ~RelayController() override;

  [[nodiscard]] const AppState& state() const noexcept;
  [[nodiscard]] const Repository* currentRepository() const noexcept;
  [[nodiscard]] Account commitIdentity() const;
  [[nodiscard]] QString boundAccountId(const QString& repositoryPath) const;
  [[nodiscard]] QString resolvedAccountId(const QString& repositoryPath) const;
  [[nodiscard]] QString resolvedSshProfileId(const QString& repositoryPath) const;

 public slots:
  void start();
  void checkRuntimes();
  void setPreferences(relay::Preferences preferences);
  // Saves window layout without publishing state: it changes nothing the
  // views render, and a failed save is cosmetic.
  void saveLayout(const QJsonObject& layout);
  void synchronizeAccounts();
  void connectAccount();
  void cancelAccountConnection();
  void setActiveAccount(const QString& accountId);
  void removeAccount(const QString& accountId);
  void requestGitHubRepositories(const QString& accountId = {});
  void connectForgeAccount(relay::ForgeKind kind, const QString& server, QString token);
  void removeForgeAccount(const QString& accountId);
  void requestForgeRepositories(const QString& accountId);
  void cancelForgeRepositoryRequest();
  void retryForgeCredentialCleanup();
  void requestAccountEmails(const QString& accountId);
  void setAccountEmail(const QString& accountId, const QString& requestedEmail);
  // An absolute path to an existing SSH key signs this account's commits;
  // an empty path follows the user's Git configuration again.
  void setAccountSigningKey(const QString& accountId, const QString& keyPath);

  void openRepository(const QString& repositoryPath);
  void refreshRepository();
  void closeRepository();
  void requestFileDiff(const QString& filePath);
  void requestHistory(int skip = 0, int limit = 50, const QString& anchor = {}, const QString& reference = {});
  // Searches the whole history in the scope requestHistory would read. A
  // higher limit answers with the same commits followed by further ones.
  void searchHistory(const QString& query, const QString& reference = {}, int limit = historySearchLimit,
                     relay::HistorySearchField field = HistorySearchField::any);
  void cancelHistorySearch() { ++searchGeneration_; }
  // parentIndex, counted from 1, is the parent a merge is compared with.
  void requestCommitDetail(const QString& hash, int parentIndex = 1);
  void requestCommitFileDiff(const QString& hash, const QString& filePath, int parentIndex = 1);
  void commit(const QStringList& files, const QString& summary, const QString& description,
              const QString& accountId = {}, const QString& coAuthors = {});
  void fetchOrigin(const QString& accountId = {}, bool allBranches = false);
  void pushOrigin(const QString& accountId = {}, const QString& forceExpected = {});
  void deleteOriginBranch(const QString& accountId, const QString& branch, const QString& expected);
  void pullOrigin(const QString& accountId = {});
  // Finds the current branch's open GitHub pull request, or GitHub's page
  // for creating one, and emits pullRequestReady with that HTTPS URL.
  void openPullRequest(const QString& accountId = {});
  void requestUnpublishedCommits();
  // Emits rebasePlanReady so the window can warn before published commits are rewritten.
  void planRebase(const QString& onto);
  void listOriginTags(const QString& accountId = {});
  void pushOriginTag(const QString& accountId, const QString& tag);
  void deleteOriginTag(const QString& accountId, const QString& tag, const QString& expected);
  void openRepositoryIn(ExternalTarget target);
  void detectEditors();
  void compareBranches(const QString& base, const QString& compare);
  void requestComparisonFileDiff(const QString& from, const QString& to, const QString& filePath);
  void rewriteUnpublishedCommits(const QList<CommitRewriteStep>& steps);
  // Reads a conflicted file for line-by-line resolution (conflictFileReady),
  // and saves and stages its resolved text as a "repository-action".
  void requestConflictFile(const QString& filePath);
  void saveConflictResolution(const QString& filePath, const QString& contentHash, const QString& content);
  void executeRepositoryAction(relay::RepositoryAction action, const QString& target = {},
                               const QStringList& paths = {});
  void createLocalRepository(const QString& destinationPath);
  void publishRepository(const QString& name, const QString& description, bool isPrivate, const QString& accountId = {});
  void createBranch(const QString& branch, const QString& startPoint = {});
  void switchBranch(const QString& branch);
  void cloneRepository(const QString& remoteUrl, const QString& parentPath,
                       const QString& repositoryName, const QString& accountId = {},
                       const QString& sshProfileId = {});

  void scanFolder(const QString& folderPath);
  void backfillRepositoryMetadata();
  void removeRepository(const QString& repositoryPath);
  void setRepositoryOrder(RepositoryOrderMode mode, SortDirection direction);
  void setManualOrder(const QStringList& repositoryPaths);
  void setRepositoryAccount(const QString& repositoryPath, const QString& accountId);

  void saveSshProfile(const SshProfile& profile);
  void removeSshProfile(const QString& profileId);
  void setRepositorySshProfile(const QString& repositoryPath, const QString& profileId);
  void testSshProfile(const SshProfile& profile);

 signals:
  void runtimeIssuesChanged(const QStringList& issues);
  void stateChanged(relay::AppState state);
  void currentRepositoryChanged(relay::Repository repository);
  void repositoryClosed();
  void commitCreated(QString repositoryPath);
  // A pull found local and origin commits on both sides and changed nothing.
  // upstreamRef is the fetched refs/remotes/origin/... to merge or rebase onto.
  void pullDiverged(QString repositoryPath, QString upstreamRef);
  void pullRequestReady(QString repositoryPath, QString url, bool existing);
  void unpublishedCommitsReady(QString repositoryPath, QList<relay::UnpublishedCommit> commits);
  void rebasePlanReady(QString repositoryPath, relay::RebasePlan plan);
  void originTagsReady(QString repositoryPath, QList<QPair<QString, QString>> tags);
  void originTagChanged(QString repositoryPath, QString message);
  // Detected editors as id and display name; program paths stay here.
  void editorsDetected(QList<QPair<QString, QString>> editors);
  void comparisonReady(QString repositoryPath, relay::BranchComparison comparison);
  void comparisonFileDiffReady(QString repositoryPath, QString from, QString to, QString filePath, QString diff);
  void conflictFileReady(QString repositoryPath, relay::ConflictFile file);
  void commitUndone(QString repositoryPath, QString summary, QString description);
  void filePreviewReady(QString repositoryPath, QString filePath, relay::FilePreview preview);
  void commitFilePreviewReady(QString repositoryPath, QString hash, QString filePath, relay::FilePreview preview);
  void fileDiffReady(QString repositoryPath, QString filePath, QString diff);
  void historyReady(QString repositoryPath, relay::HistoryPage page);
  void historySearchReady(QString repositoryPath, QString query, QList<relay::HistoryCommit> commits, bool truncated);
  void commitDetailReady(QString repositoryPath, relay::CommitDetail detail);
  void commitFileDiffReady(QString repositoryPath, QString hash, QString filePath,
                           QString diff);
  void forgeRepositoriesReady(QString accountId, QList<relay::ForgeRepository> repositories);
  void forgeAccountConnected(QString accountId);
  void githubRepositoriesReady(relay::GitHubRepositoryPage page);
  void accountEmailsReady(QString accountId, QList<relay::EmailChoice> choices,
                          QString currentEmail);
  void loginProgress(relay::GitHubLoginProgress progress);
  void repositoryScanFinished(relay::RepositoryScanResult result);
  void sshTestFinished(relay::SshTestResult result);
  void busyChanged(QString operation, bool busy);
  void operationFailed(QString operation, QString message);

 private:
  template <typename Result, typename Work, typename Completion>
  void runAsync(QString operation, Work&& work, Completion&& completion,
                std::function<bool()> isCurrent = {}) {
    const bool repositoryMutation = QStringList{QStringLiteral("commit"), QStringLiteral("fetch"),
        QStringLiteral("push"), QStringLiteral("pull"), QStringLiteral("switch-branch"),
        QStringLiteral("create-branch"), QStringLiteral("delete-remote-branch"), QStringLiteral("origin-tag"), QStringLiteral("repository-action"), QStringLiteral("publish-repository"), QStringLiteral("create-repository"), QStringLiteral("clone")}.contains(operation);
    const bool accountMutation = QStringList{QStringLiteral("connect-account"),
        QStringLiteral("active-account"), QStringLiteral("remove-account"),
        QStringLiteral("connect-forge-account")}.contains(operation);
    if ((repositoryMutation && (repositoryMutationActive_ || accountMutationActive_)) ||
        (accountMutation && (accountMutationActive_ || repositoryMutationActive_))) {
      emit operationFailed(operation, QStringLiteral("Wait for the current operation to finish."));
      return;
    }
    if (repositoryMutation) { repositoryMutationActive_ = true; repositoryMutationOperation_ = operation; }
    if (accountMutation) { accountMutationActive_ = true; ++accountGeneration_; }
    emit busyChanged(operation, true);
    auto* watcher = new QFutureWatcher<Result>(this);
    connect(watcher, &QFutureWatcher<Result>::finished, this,
            [this, watcher, operation = std::move(operation),
             completion = std::forward<Completion>(completion),
             isCurrent = std::move(isCurrent), repositoryMutation, accountMutation]() mutable {
              // Release mutation locks before running completion so follow-up
              // actions triggered from completion signals (such as Merge from
              // pullDiverged) are not rejected by the finishing operation.
              if (repositoryMutation) { repositoryMutationActive_ = false; repositoryMutationOperation_.clear(); }
              if (accountMutation) accountMutationActive_ = false;
              try {
                // Check before retrieving the result: stale failures must not
                // replace the state of a newer request either.
                if (!isCurrent || isCurrent()) {
                  try {
                    completion(watcher->future().result());
                  } catch (const QUnhandledException& error) {
                    // QtConcurrent wraps standard exceptions. Preserve the
                    // service's actionable message across the worker boundary.
                    if (error.exception()) std::rethrow_exception(error.exception());
                    throw;
                  }
                }
              } catch (const std::exception& error) {
                emit operationFailed(operation, QString::fromUtf8(error.what()));
              } catch (...) {
                emit operationFailed(operation, QStringLiteral("The operation failed."));
              }
              watcher->deleteLater();
              emit busyChanged(operation, false);
            });
    watcher->setFuture(QtConcurrent::run(workerPool_.get(), std::forward<Work>(work)));
  }

  void persistState();
  void publishState();
  void rememberRepository(const Repository& repository);
  void rememberSummaries(const QList<RepositorySummary>& summaries);
  void invalidateRepositoryRequests();
  [[nodiscard]] const Account* account(const QString& requestedId,
                                       const QString& repositoryPath = {}) const;
  [[nodiscard]] QString sshCommand(const QString& repositoryPath,
                                   const QString& remote) const;
  [[nodiscard]] QString normalizePath(const QString& path) const;
  void gate(const QString& operation, const QString& key) const;

  struct AliveState {
    std::mutex mutex;
    RelayController* controller{};
  };

  RelayControllerConfig config_;
  // Workers capture service handles and alive_, never the controller, so a
  // task still blocked when the controller goes (a forge request, a long
  // clone) may outlive it: the destructor waits briefly, then lets it finish
  // on its own rather than holding up quitting.
  std::unique_ptr<QThreadPool> workerPool_{std::make_unique<QThreadPool>()};
  std::shared_ptr<AliveState> alive_{std::make_shared<AliveState>()};
  std::unique_ptr<RelayStore> store_;
  std::shared_ptr<GitService> git_;
  std::shared_ptr<GitHubAuth> auth_;
  std::shared_ptr<GitHubApi> github_;
  std::shared_ptr<ForgeService> forge_;
  std::shared_ptr<CredentialStore> credentials_;
  quint64 forgeRepositoriesGeneration_{};
  bool forgeCleanupActive_{};
  std::shared_ptr<AvatarCache> avatars_;
  std::shared_ptr<SshService> ssh_;
  AppState state_;
  AppState persistedState_;
  bool repositoryMutationActive_{};
  QString repositoryMutationOperation_;
  bool accountMutationActive_{};
  std::shared_ptr<std::atomic_bool> loginCanceled_{std::make_shared<std::atomic_bool>(false)};
  std::unique_ptr<Repository> currentRepository_;
  quint64 accountGeneration_{};
  quint64 accountEmailsGeneration_{};
  quint64 githubRepositoriesGeneration_{};
  quint64 repositoryGeneration_{};
  quint64 diffGeneration_{};
  quint64 historyGeneration_{};
  quint64 searchGeneration_{};
  quint64 detailGeneration_{};
  quint64 comparisonGeneration_{};
  quint64 comparisonDiffGeneration_{};
  quint64 commitDiffGeneration_{};
  quint64 conflictFileGeneration_{};
  quint64 sshTestGeneration_{};
  quint64 rebasePlanGeneration_{};
  quint64 unpublishedGeneration_{};
  quint64 originTagsGeneration_{};
  quint64 pullRequestGeneration_{};
};

}  // namespace relay

Q_DECLARE_METATYPE(relay::AppState)
Q_DECLARE_METATYPE(relay::GitHubRepositoryPage)
Q_DECLARE_METATYPE(relay::RepositoryScanResult)
Q_DECLARE_METATYPE(relay::GitHubLoginProgress)
Q_DECLARE_METATYPE(relay::SshTestResult)
Q_DECLARE_METATYPE(QList<relay::EmailChoice>)
