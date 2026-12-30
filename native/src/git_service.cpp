#include "relay/git_service.hpp"
#include "relay/runtime_check.hpp"

#include "relay/process_runner.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QBuffer>
#include <QImageReader>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <limits>
#include <mutex>
#include <optional>
#include <utility>

namespace relay {
namespace {

constexpr qsizetype maximumGitOutputBytes = 20 * 1024 * 1024;
// Git with --progress reports at least once a second while it transfers,
// resolves deltas or checks out files; this much silence means it is stuck.
constexpr int gitTransferIdleMilliseconds = 120000;

QString diffTooLargeMessage() {
  return QStringLiteral("Diff is too large to preview (limit: 20 MiB).");
}
constexpr qsizetype maximumUntrackedStatBytes = 2 * 1024 * 1024;

struct RepositoryIdentity {
  QString owner;
  QString name;
};

struct FileStats {
  qsizetype added{};
  qsizetype removed{};
};

QString trimEnd(QString value) {
  while (!value.isEmpty() && value.back().isSpace()) value.chop(1);
  return value;
}

// Drops the progress meters (\r-separated updates such as "Receiving objects:
// 45% (…)") and "Cloning into" from a transfer's stderr, keeping its errors.
QString withoutProgress(const QString& value) {
  static const QRegularExpression meter(
      QStringLiteral(R"(^(remote: )?(Total \d|[A-Za-z][A-Za-z ]*:\s+(\d+% \(|\d+, done\.)))"));
  static const QRegularExpression cloning(QStringLiteral(R"(^Cloning into )"));
  QStringList kept;
  for (const auto& line : value.split(QRegularExpression(QStringLiteral(R"([\r\n]+)")), Qt::SkipEmptyParts)) {
    const auto trimmed = line.trimmed();
    if (trimmed.isEmpty() || trimmed == QStringLiteral("remote:") || meter.match(trimmed).hasMatch() ||
        cloning.match(trimmed).hasMatch())
      continue;
    kept.push_back(trimmed);
  }
  return kept.join(u'\n');
}

QString cleanGitError(QString value) {
  value = value.trimmed();
  static const QRegularExpression fatalPrefix(QStringLiteral(R"(^fatal:\s*)"),
                                               QRegularExpression::CaseInsensitiveOption);
  value.remove(fatalPrefix);
  return value.isEmpty() ? QStringLiteral("Git command failed") : value;
}

QString fieldAt(const QStringList& fields, const qsizetype index) {
  return index >= 0 && index < fields.size() ? fields.at(index) : QString{};
}

QDateTime gitDate(const QString& value) {
  return QDateTime::fromString(value.trimmed(), Qt::ISODate);
}

std::optional<QDateTime> optionalGitDate(const QString& value) {
  const auto parsed = gitDate(value);
  return parsed.isValid() ? std::optional<QDateTime>(parsed) : std::nullopt;
}

qsizetype numericStat(const QString& value) {
  bool ok = false;
  const auto parsed = value.toLongLong(&ok);
  if (!ok || parsed < 0) return 0;
  const auto maximum = static_cast<qlonglong>(std::numeric_limits<qsizetype>::max());
  return static_cast<qsizetype>(std::min(parsed, maximum));
}

QString displayDirectory(const QString& filePath) {
  const auto directory = QFileInfo(filePath).path();
  return directory == QStringLiteral(".") ? QStringLiteral("Repository root") : directory;
}

RepositoryIdentity repositoryIdentity(QString remote, const QString& root) {
  remote.replace(u'\\', u'/');
  static const QRegularExpression github(
      QStringLiteral(R"(github\.com[/:]([^/]+)/([^/]+?)(?:\.git)?$)"),
      QRegularExpression::CaseInsensitiveOption);
  const auto match = github.match(remote);
  if (match.hasMatch()) return {match.captured(1), match.captured(2)};

  const QDir rootDirectory(root);
  QDir parentDirectory(rootDirectory);
  parentDirectory.cdUp();
  return {parentDirectory.dirName(), rootDirectory.dirName()};
}

struct StatusRecord {
  QString code;
  QString path;
  QString oldPath;
};

QList<StatusRecord> statusRecords(const QString& text) {
  QList<StatusRecord> records;
  const auto fields = text.split(QChar(0), Qt::KeepEmptyParts);
  for (qsizetype i = 0; i < fields.size(); ++i) {
    const auto& field = fields.at(i);
    if (field.size() < 4) continue;
    StatusRecord record{field.left(2), field.mid(3), {}};
    if (record.code.contains(u'R') || record.code.contains(u'C')) {
      if (++i >= fields.size()) break;
      record.oldPath = fields.at(i);
    }
    records.push_back(std::move(record));
  }
  return records;
}

struct NumstatRecord {
  QString path;
  QString oldPath;
  qsizetype added{};
  qsizetype removed{};
  bool binary{};
};

QList<NumstatRecord> numstatRecords(const QString& text) {
  QList<NumstatRecord> records;
  const auto fields = text.split(QChar(0), Qt::KeepEmptyParts);
  for (qsizetype i = 0; i < fields.size(); ++i) {
    const auto& field = fields.at(i);
    const auto firstTab = field.indexOf(u'\t');
    const auto secondTab = field.indexOf(u'\t', firstTab + 1);
    if (firstTab < 0 || secondTab < 0) continue;
    const auto added = field.left(firstTab);
    const auto removed = field.mid(firstTab + 1, secondTab - firstTab - 1);
    NumstatRecord record{field.mid(secondTab + 1), {}, numericStat(added),
                         numericStat(removed), added == u"-" || removed == u"-"};
    if (record.path.isEmpty()) {
      if (i + 2 >= fields.size()) break;
      record.oldPath = fields.at(++i);
      record.path = fields.at(++i);
    }
    records.push_back(std::move(record));
  }
  return records;
}

QHash<QString, FileStatus> parseNameStatus(const QString& text) {
  QHash<QString, FileStatus> statuses;
  const auto fields = text.split(QChar(0), Qt::KeepEmptyParts);
  for (qsizetype i = 0; i + 1 < fields.size(); ++i) {
    const auto code = fields.at(i);
    if (code.isEmpty()) continue;
    auto path = fields.at(++i);
    if (code.startsWith(u'R') || code.startsWith(u'C')) {
      if (++i >= fields.size()) break;
      path = fields.at(i);
    }
    statuses.insert(path, code.startsWith(u'A') ? FileStatus::added
                            : code.startsWith(u'D') ? FileStatus::deleted
                                                    : FileStatus::modified);
  }
  return statuses;
}

QStringList nonEmptyLines(const QString& value) {
  return value.split(u'\n', Qt::SkipEmptyParts);
}

QStringList splitRefs(const QString& value) {
  auto refs = value.split(QStringLiteral(", "), Qt::SkipEmptyParts);
  for (auto& ref : refs) ref = ref.trimmed();
  return refs;
}

// With -z, tformat terminates every record with NUL. Use NUL between
// fields as well, so control characters in a subject cannot forge a parent
// or an extra commit for a later walk.
const auto historyFormat = QStringLiteral("--pretty=tformat:%H%x00%h%x00%P%x00%s%x00%an%x00%ae%x00%aI%x00%D%x00%ct");

void readHistoryRecords(const QString& text, auto consume) {
  constexpr qsizetype width = 9;
  const auto fields = text.split(QChar::Null);
  if (!fields.constLast().isEmpty() || (fields.size() - 1) % width != 0)
    throw ProcessError(QStringLiteral("Git returned an incomplete history record."));
  for (qsizetype i = 0; i + width < fields.size(); i += width) {
    HistoryCommit commit;
    commit.fullHash = fields.at(i);
    commit.hash = fields.at(i + 1);
    commit.parents = fields.at(i + 2).split(u' ', Qt::SkipEmptyParts);
    commit.title = fields.at(i + 3);
    commit.author = fields.at(i + 4);
    commit.email = fields.at(i + 5);
    commit.date = gitDate(fields.at(i + 6));
    commit.refs = splitRefs(fields.at(i + 7));
    consume(std::move(commit), fields.at(i + 8).toLongLong());
  }
}

// The parent a commit is compared with, or nothing for a root commit.
QString comparedParent(const QStringList& parents, const int parentIndex) {
  if (parentIndex < 1 || parentIndex > std::max<qsizetype>(parents.size(), 1))
    throw ProcessError(QStringLiteral("This commit has no parent %1.").arg(parentIndex));
  return parents.isEmpty() ? QString{} : parents.at(parentIndex - 1);
}

QProcessEnvironment sshEnvironment(const QString& sshCommand, const QString& remote) {
  QProcessEnvironment environment;
  if (!sshCommand.isEmpty() && GitService::isSshRemote(remote)) {
    environment.insert(QStringLiteral("GIT_SSH_COMMAND"), sshCommand);
  }
  return environment;
}

void insertEnvironment(QProcessEnvironment& destination, const QProcessEnvironment& source) {
  for (const auto& key : source.keys()) destination.insert(key, source.value(key));
}

QString defaultSourceRoot() {
#ifdef RELAY_SOURCE_DIR
  return QStringLiteral(RELAY_SOURCE_DIR);
#else
  return {};
#endif
}

QString defaultResourcesPath() {
  const auto applicationDirectory = QCoreApplication::instance()
                                        ? QCoreApplication::applicationDirPath()
                                        : QDir::currentPath();
#ifdef Q_OS_MACOS
  return QDir::cleanPath(QDir(applicationDirectory).absoluteFilePath(QStringLiteral("../Resources")));
#elif defined(Q_OS_WIN)
  const auto resources = QDir(applicationDirectory).absoluteFilePath(QStringLiteral("resources"));
  return QDir(resources).exists() ? resources : applicationDirectory;
#else
  return QDir(applicationDirectory).absoluteFilePath(QStringLiteral("resources"));
#endif
}

}  // namespace

// Topological order makes Git walk the whole history before printing the
// first commit unless the repository has a commit-graph file: on an 80,000
// commit repository that is over a second for 50 commits and barely more for
// 5,000. Reading a large window once and paging from memory keeps scrolling
// to one such walk per window instead of one per page.
struct HistoryCache {
  // Where Git's date-ordered walk stands after a window's last commit, so the
  // next window continues there instead of walking all of it again to --skip.
  //
  // Git keeps the commits it has found in a queue: newest commit date first
  // and, for equal dates, first found first. It prints the head and queues
  // those of its parents it had not found before. Given `queue` as its tips, a
  // new Git starts with that same queue. It only lacks what the previous one
  // had printed: with skewed or equal dates a parent can be printed before its
  // child, and the child then brings it back. All parents of a printed commit
  // are in `found`, so such repeats lead only to more repeats or to commits
  // already queued. Dropping them leaves the order of one uninterrupted walk.
  struct DateCursor {
    explicit DateCursor(const QString& tip) : queue{tip}, found{tip} {}

    // Moves past `records`, which Git printed next, and returns the new ones.
    // Discard the cursor if Git's walk no longer follows the queue.
    // Only object names are queued, because the queue becomes Git's input.
    [[nodiscard]] std::optional<QList<HistoryCommit>> advance(const QList<HistoryCommit>& records) {
      static const QRegularExpression objectName(QStringLiteral("^(?:[0-9a-f]{40}|[0-9a-f]{64})$"));
      QList<HistoryCommit> fresh;
      fresh.reserve(records.size());
      for (const auto& record : records) {
        const auto position = queue.indexOf(record.fullHash);
        if (position < 0) {
          if (found.contains(record.fullHash)) continue;
          return std::nullopt;
        }
        queue.removeAt(position);
        for (const auto& parent : record.parents) {
          if (found.contains(parent)) continue;
          if (!objectName.match(parent).hasMatch()) return std::nullopt;
          found.insert(parent);
          queue.append(parent);
        }
        fresh.append(record);
      }
      return fresh;
    }

    QStringList queue;    // found but not printed, in the order Git found them
    QSet<QString> found;  // printed or queued
  };
  struct Window {
    QString key;
    QString head;
    int start{};
    QList<HistoryCommit> commits;
    bool complete{};
    std::optional<DateCursor> cursor;  // unless topological or complete
  };
  // A topological walk costs about the same for 5,000 commits as for 50;
  // date order streams, so its window only needs to save process launches.
  static constexpr int topologicalWindow = 5000;
  static constexpr int dateWindow = 2000;
  static constexpr qsizetype capacity = 4;
  // Commits a cursor may remember, at most about 25 MB in all windows.
  // Windows further down a longer history use --skip.
  static constexpr qsizetype cursorCapacity = 100000;
  std::mutex mutex;
  QList<Window> windows;  // most recent first
  // First-commit dates by repository root and HEAD commit.
  static constexpr qsizetype firstCommitCapacity = 512;
  QHash<QString, std::optional<QDateTime>> firstCommits;
};

GitService::GitService(QString resourcesPath, QString sourceRoot)
    : resourcesPath_(resourcesPath.isEmpty() ? defaultResourcesPath()
                                             : QDir::cleanPath(std::move(resourcesPath))),
      sourceRoot_(sourceRoot.isEmpty() ? defaultSourceRoot()
                                       : QDir::cleanPath(std::move(sourceRoot))),
      historyCache_(std::make_shared<HistoryCache>()) {}

QString GitService::gitExecutable() const {
#ifdef Q_OS_WIN
  const auto packagedRelative = QStringLiteral("git/cmd/git.exe");
  const auto developmentRelative = QStringLiteral("runtime/git/win-x64/cmd/git.exe");
#elif defined(Q_OS_MACOS)
  const auto packagedRelative = QStringLiteral("git/bin/git");
  const auto developmentRelative = QStringLiteral("runtime/git/mac-arm64/bin/git");
#else
  const auto packagedRelative = QStringLiteral("git/bin/git");
  const auto developmentRelative = QStringLiteral("runtime/git/linux-x64/bin/git");
#endif
  if (!resourcesPath_.isEmpty()) {
    const auto packaged = QDir(resourcesPath_).absoluteFilePath(packagedRelative);
    if (QFileInfo::exists(packaged)) return packaged;
  }
  if (!sourceRoot_.isEmpty()) {
    const auto development = QDir(sourceRoot_).absoluteFilePath(developmentRelative);
    if (QFileInfo::exists(development)) return development;
  }
  return systemRuntimeExecutable(RuntimeTool::git);
}

QProcessEnvironment GitService::gitProcessEnvironment(
    const QProcessEnvironment& overrides) const {
  auto environment = QProcessEnvironment::systemEnvironment();
  for (const auto& key : {QStringLiteral("GIT_DIR"), QStringLiteral("GIT_WORK_TREE"),
      QStringLiteral("GIT_INDEX_FILE"), QStringLiteral("GIT_COMMON_DIR"), QStringLiteral("GIT_OBJECT_DIRECTORY"),
      QStringLiteral("GIT_ALTERNATE_OBJECT_DIRECTORIES"), QStringLiteral("GIT_LITERAL_PATHSPECS"),
      QStringLiteral("GIT_GLOB_PATHSPECS"), QStringLiteral("GIT_NOGLOB_PATHSPECS"), QStringLiteral("GIT_ICASE_PATHSPECS")}) environment.remove(key);
  environment.remove(QStringLiteral("RELAY_GIT_TOKEN"));
  environment.remove(QStringLiteral("RELAY_GIT_USERNAME"));
  environment.remove(QStringLiteral("GH_TOKEN"));
  environment.remove(QStringLiteral("GITHUB_TOKEN"));
  const auto executable = gitExecutable();
  if (executable.startsWith(QDir(resourcesPath_).absoluteFilePath(QStringLiteral("git/"))) ||
      executable.startsWith(QDir(sourceRoot_).absoluteFilePath(QStringLiteral("runtime/git/")))) {
    const auto root = QDir::cleanPath(QDir(QFileInfo(executable).absolutePath())
                                          .absoluteFilePath(QStringLiteral("..")));
    QStringList bundledPaths;
#ifdef Q_OS_WIN
    bundledPaths = {
        QDir(root).absoluteFilePath(QStringLiteral("cmd")),
        QDir(root).absoluteFilePath(QStringLiteral("mingw64/bin")),
        QDir(root).absoluteFilePath(QStringLiteral("usr/bin")),
    };
    environment.insert(QStringLiteral("GIT_EXEC_PATH"),
                       QDir(root).absoluteFilePath(QStringLiteral("mingw64/libexec/git-core")));
    environment.insert(QStringLiteral("GIT_TEMPLATE_DIR"),
                       QDir(root).absoluteFilePath(
                           QStringLiteral("mingw64/share/git-core/templates")));
    environment.insert(QStringLiteral("GIT_SSL_CAINFO"),
                       QDir(root).absoluteFilePath(
                           QStringLiteral("mingw64/etc/ssl/certs/ca-bundle.crt")));
#else
    bundledPaths = {
        QDir(root).absoluteFilePath(QStringLiteral("bin")),
        QDir(root).absoluteFilePath(QStringLiteral("libexec/git-core")),
    };
    environment.insert(QStringLiteral("GIT_EXEC_PATH"),
                       QDir(root).absoluteFilePath(QStringLiteral("libexec/git-core")));
    environment.insert(QStringLiteral("GIT_TEMPLATE_DIR"),
                       QDir(root).absoluteFilePath(QStringLiteral("share/git-core/templates")));
#endif
    environment.insert(QStringLiteral("GIT_CONFIG_SYSTEM"),
                       QDir(root).absoluteFilePath(QStringLiteral("etc/gitconfig")));
    const auto inheritedPath = environment.value(QStringLiteral("PATH"));
    if (!inheritedPath.isEmpty()) bundledPaths.push_back(inheritedPath);
    environment.insert(QStringLiteral("PATH"), bundledPaths.join(QDir::listSeparator()));
  }
  insertEnvironment(environment, overrides);
  return environment;
}

QString GitService::runGit(const QString& repositoryPath, const QStringList& arguments,
                           const QProcessEnvironment& overrides, const bool preserveOutput, const bool literalPaths, const QByteArray& standardInput) const {
  QStringList processArguments{QStringLiteral("-C"), repositoryPath};
  if (literalPaths) processArguments.prepend(QStringLiteral("--literal-pathspecs"));
  processArguments.append(arguments);
  ProcessRequest request{gitExecutable(), processArguments};
  request.environment = gitProcessEnvironment(overrides);
  request.standardInput = standardInput;
  request.timeoutMilliseconds = 120000;
  request.maximumOutputBytes = maximumGitOutputBytes;
  try {
    const auto output = QString::fromUtf8(ProcessRunner::run(request).standardOutput);
    return preserveOutput ? output : trimEnd(output);
  } catch (const ProcessError& error) {
    throw ProcessError(cleanGitError(error.qMessage()), error.result());
  }
}

QString GitService::runGitWithoutRepository(
    const QStringList& arguments, const QProcessEnvironment& overrides,
    const QString& workingDirectory) const {
  ProcessRequest request{gitExecutable(), arguments};
  request.workingDirectory = workingDirectory;
  request.environment = gitProcessEnvironment(overrides);
  request.timeoutMilliseconds = 120000;
  request.maximumOutputBytes = maximumGitOutputBytes;
  try {
    return trimEnd(QString::fromUtf8(ProcessRunner::run(request).standardOutput));
  } catch (const ProcessError& error) {
    throw ProcessError(cleanGitError(error.qMessage()), error.result());
  }
}

QString GitService::runGitTransfer(const QString& repositoryPath, const QStringList& arguments,
                                   const QProcessEnvironment& overrides,
                                   const QString& workingDirectory) const {
  QStringList processArguments;
  if (!repositoryPath.isEmpty()) processArguments = {QStringLiteral("-C"), repositoryPath};
  processArguments.append(arguments);
  ProcessRequest request{gitExecutable(), processArguments};
  request.workingDirectory = repositoryPath.isEmpty() ? workingDirectory : QString{};
  request.environment = gitProcessEnvironment(overrides);
  request.timeoutMilliseconds = 0;
  request.idleTimeoutMilliseconds = gitTransferIdleMilliseconds;
  request.maximumOutputBytes = maximumGitOutputBytes;
  try {
    return trimEnd(QString::fromUtf8(ProcessRunner::run(request).standardOutput));
  } catch (const ProcessError& error) {
    throw ProcessError(cleanGitError(withoutProgress(error.qMessage())), error.result());
  }
}

QString GitService::runGitOrEmpty(const QString& repositoryPath,
                                  const QStringList& arguments) const {
  try {
    return runGit(repositoryPath, arguments);
  } catch (const ProcessError&) {
    return {};
  }
}

QList<ChangedFile> GitService::parseStatus(const QString& statusText, const QString& statText,
                                           const QString& root) {
  QHash<QString, FileStats> stats;
  for (const auto& record : numstatRecords(statText))
    stats.insert(record.path, {record.added, record.removed});

  QList<ChangedFile> files;
  for (const auto& record : statusRecords(statusText)) {
    const auto& code = record.code;
    const auto& filePath = record.path;

    auto values = stats.value(filePath);
    if (code == QStringLiteral("??") && values.added == 0) {
      QFile file(root + u'/' + filePath);
      const QFileInfo info(file);
      if (info.isSymLink()) values.added = 1;
      else if (info.isFile() && file.open(QIODevice::ReadOnly) && file.size() < maximumUntrackedStatBytes) {
        const auto buffer = file.read(maximumUntrackedStatBytes);
        if (!buffer.contains('\0')) values.added = buffer.count('\n') + (!buffer.isEmpty() && !buffer.endsWith('\n') ? 1 : 0);
      }
    }

    const auto status = fileStatusFromGit(code);
    files.push_back({filePath, QFileInfo(filePath).fileName(), displayDirectory(filePath), status,
                     values.added, values.removed, false});
  }
  return files;
}

QList<HistoryItem> GitService::parseHistory(const QString& logText) {
  QList<HistoryItem> history;
  const auto records = logText.split(QChar(0x1e), Qt::SkipEmptyParts);
  for (const auto& untrimmed : records) {
    const auto record = untrimmed.trimmed();
    if (record.isEmpty()) continue;
    const auto fields = record.split(QChar(0x1f), Qt::KeepEmptyParts);
    history.push_back({fieldAt(fields, 0), fieldAt(fields, 1), fieldAt(fields, 2),
                       fieldAt(fields, 3), fieldAt(fields, 4), gitDate(fieldAt(fields, 5))});
  }
  return history;
}

QList<HistoryCommit> GitService::parseHistoryPage(const QString& logText) {
  QList<HistoryCommit> history;
  readHistoryRecords(logText, [&](HistoryCommit commit, qint64) { history.append(std::move(commit)); });
  return history;
}

std::optional<QDateTime> GitService::latestCommitDate(const QString& root) const {
  return optionalGitDate(runGitOrEmpty(root, {QStringLiteral("log"), QStringLiteral("-1"),
                                               QStringLiteral("--format=%cI")}));
}

std::optional<QDateTime> GitService::firstCommitDate(const QString& root) const {
  // Finding root commits walks the whole history (about a second on an
  // 80,000-commit repository), and every refresh asks again. The answer only
  // changes when HEAD does, so remember it per HEAD commit.
  const auto head = runGitOrEmpty(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"),
                                         QStringLiteral("--quiet"), QStringLiteral("HEAD")});
  if (head.isEmpty()) return std::nullopt;
  const auto key = root + u'\n' + head;
  {
    const std::scoped_lock lock(historyCache_->mutex);
    if (const auto found = historyCache_->firstCommits.constFind(key); found != historyCache_->firstCommits.cend())
      return *found;
  }
  // Compare instants, not ISO strings, which sort wrongly across time zones.
  std::optional<QDateTime> earliest;
  for (const auto& line : nonEmptyLines(runGitOrEmpty(
           root, {QStringLiteral("log"), QStringLiteral("--max-parents=0"), QStringLiteral("--format=%cI")}))) {
    const auto date = optionalGitDate(line.trimmed());
    if (date && (!earliest || *date < *earliest)) earliest = date;
  }
  const std::scoped_lock lock(historyCache_->mutex);
  if (historyCache_->firstCommits.size() >= HistoryCache::firstCommitCapacity) historyCache_->firstCommits.clear();
  historyCache_->firstCommits.insert(key, earliest);
  return earliest;
}

Repository GitService::readRepository(const QString& repositoryPath) const {
  const auto root = runGit(repositoryPath,
                           {QStringLiteral("rev-parse"), QStringLiteral("--show-toplevel")});
  const auto branch =
      runGitOrEmpty(root, {QStringLiteral("branch"), QStringLiteral("--show-current")});
  const auto status = runGit(
      root, {QStringLiteral("-c"), QStringLiteral("core.quotepath=false"),
             QStringLiteral("status"), QStringLiteral("--porcelain=v1"), QStringLiteral("-z"),
             QStringLiteral("--untracked-files=all")});
  const auto remote = runGitOrEmpty(
      root, {QStringLiteral("remote"), QStringLiteral("get-url"), QStringLiteral("origin")});
  const auto branches = runGitOrEmpty(
      root, {QStringLiteral("for-each-ref"), QStringLiteral("--format=%(refname:short)"),
             QStringLiteral("refs/heads/")});
  const auto historyText = runGitOrEmpty(
      root, {QStringLiteral("log"), QStringLiteral("-30"),
             QStringLiteral("--pretty=format:%H%x1f%h%x1f%s%x1f%an%x1f%ae%x1f%aI%x1e")});
  const auto latestCommit = latestCommitDate(root);
  const auto firstCommit = firstCommitDate(root);

  QString statText;
  try {
    statText = runGit(root, {QStringLiteral("diff"), QStringLiteral("--numstat"), QStringLiteral("-z"),
                             QStringLiteral("HEAD"), QStringLiteral("--")});
  } catch (const ProcessError&) {
    statText = runGitOrEmpty(root, {QStringLiteral("diff"), QStringLiteral("--numstat"), QStringLiteral("-z"),
                                    QStringLiteral("--cached"), QStringLiteral("--")});
  }

  int ahead = 0;
  int behind = 0;
  bool hasUpstream = false;
  try {
    const auto counts = runGit(
        root, {QStringLiteral("rev-list"), QStringLiteral("--left-right"),
               QStringLiteral("--count"), QStringLiteral("HEAD...@{upstream}")});
    const auto values = counts.split(QRegularExpression(QStringLiteral(R"(\s+)")),
                                     Qt::SkipEmptyParts);
    if (values.size() >= 2) {
      bool aheadOk = false;
      bool behindOk = false;
      const auto parsedAhead = values.at(0).toInt(&aheadOk);
      const auto parsedBehind = values.at(1).toInt(&behindOk);
      ahead = aheadOk ? parsedAhead : 0;
      behind = behindOk ? parsedBehind : 0;
    }
    hasUpstream = true;
  } catch (const ProcessError&) {
    if (!remote.isEmpty() && !branch.isEmpty()) {
      try {
        const auto counts = runGit(
            root,
            {QStringLiteral("rev-list"), QStringLiteral("--left-right"),
             QStringLiteral("--count"),
             QStringLiteral("HEAD...refs/remotes/origin/%1").arg(branch)});
        const auto values = counts.split(QRegularExpression(QStringLiteral(R"(\s+)")),
                                         Qt::SkipEmptyParts);
        if (values.size() >= 2) {
          bool aheadOk = false;
          bool behindOk = false;
          const auto parsedAhead = values.at(0).toInt(&aheadOk);
          const auto parsedBehind = values.at(1).toInt(&behindOk);
          ahead = aheadOk ? parsedAhead : 0;
          behind = behindOk ? parsedBehind : 0;
        }
      } catch (const ProcessError&) {
        ahead = historyText.isEmpty() ? 0 : 1;
      }
    }
  }

  const auto identity = repositoryIdentity(remote, root);
  Repository repository{root,
          identity.name,
          identity.owner,
          branch.isEmpty() ? QStringLiteral("detached HEAD") : branch,
          remote,
          nonEmptyLines(branches),
          parseStatus(status, statText, root),
          parseHistory(historyText),
          ahead,
          behind,
          hasUpstream,
          latestCommit,
          firstCommit, {}, {}, {}, {}, false, {}, {}, {}, {}};
  readOperationState(repository);
  return repository;
}

RepositorySummary GitService::readRepositorySummary(const QString& repositoryPath) const {
  const auto root = runGit(repositoryPath,
                           {QStringLiteral("rev-parse"), QStringLiteral("--show-toplevel")});
  const auto branch =
      runGitOrEmpty(root, {QStringLiteral("branch"), QStringLiteral("--show-current")});
  const auto status = runGit(
      root, {QStringLiteral("-c"), QStringLiteral("core.quotepath=false"),
             QStringLiteral("status"), QStringLiteral("--porcelain=v1"), QStringLiteral("-z"),
             QStringLiteral("--untracked-files=all")});
  const auto remote = runGitOrEmpty(
      root, {QStringLiteral("remote"), QStringLiteral("get-url"), QStringLiteral("origin")});
  const auto identity = repositoryIdentity(remote, root);
  return {root,
          identity.name,
          identity.owner,
          branch.isEmpty() ? QStringLiteral("detached HEAD") : branch,
          statusRecords(status).size(),
          QDateTime::currentDateTimeUtc(),
          std::nullopt,
          latestCommitDate(root),
          firstCommitDate(root)};
}

QString GitService::assertCommitInRepository(const QString& repositoryPath,
                                             const QString& requestedHash) const {
  const auto hash = requestedHash.trimmed();
  static const QRegularExpression validHash(QStringLiteral(R"(^[0-9a-f]{7,64}$)"),
                                             QRegularExpression::CaseInsensitiveOption);
  if (!validHash.match(hash).hasMatch()) throw ProcessError(QStringLiteral("Invalid commit hash."));
  try {
    static_cast<void>(runGit(repositoryPath,
                             {QStringLiteral("cat-file"), QStringLiteral("-e"),
                              QStringLiteral("%1^{commit}").arg(hash)}));
  } catch (const ProcessError&) {
    throw ProcessError(QStringLiteral("That commit is not in this repository."));
  }
  return hash;
}

HistoryPage GitService::readHistoryPage(const QString& repositoryPath, const int skip,
                                        const int limit, const QString& requestedAnchor, const bool allBranches, const QString& reference,
                                        const bool topological) const {
  const auto boundedSkip = std::max(0, skip);
  const auto boundedLimit = std::clamp(limit == 0 ? 50 : limit, 1, historyBatchLimit);
  // Several tips need topological order for a coherent graph; one branch in
  // plain date order streams without walking the whole history.
  const auto keyFor = [&](const QString& anchor) {
    const bool topo = topological || anchor.contains(u'|');
    return repositoryPath + u'\n' + anchor + (topo ? QStringLiteral("\ntopo") : QStringLiteral("\ndate"));
  };
  const auto slice = [&](const HistoryCache::Window& window, const QString& anchor) {
    const qsizetype offset = boundedSkip - window.start;
    auto commits = window.commits.mid(offset, boundedLimit);
    const bool end = window.complete && offset + boundedLimit >= window.commits.size();
    return HistoryPage{std::move(commits), window.head, anchor, end};
  };
  // Later pages of a snapshot come from memory without starting Git. A first
  // page (no snapshot yet) always reads fresh, so ref decorations reflect the
  // repository as it is now.
  std::optional<HistoryCache::DateCursor> cursor;
  QList<HistoryCommit> commits;
  if (!requestedAnchor.isEmpty()) {
    const auto key = keyFor(requestedAnchor);
    const std::scoped_lock lock(historyCache_->mutex);
    for (const auto& window : std::as_const(historyCache_->windows)) {
      if (window.key != key || boundedSkip < window.start) continue;
      const qsizetype offset = boundedSkip - window.start;
      if (offset + boundedLimit <= window.commits.size() || window.complete) return slice(window, requestedAnchor);
      // This window ends inside the page or right before it.
      if (!cursor && window.cursor && offset <= window.commits.size()) {
        cursor = window.cursor;
        commits = window.commits.mid(offset);
      }
    }
  }

  const auto root = runGit(repositoryPath,
                           {QStringLiteral("rev-parse"), QStringLiteral("--show-toplevel")});
  const auto head =
      runGitOrEmpty(root, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
  if (head.isEmpty() && !allBranches && reference.isEmpty()) return {{}, {}, {}, true};

  QStringList tips;
  if (!requestedAnchor.isEmpty()) {
    tips = allBranches ? requestedAnchor.split(u'|', Qt::SkipEmptyParts) : QStringList{requestedAnchor};
    static const QRegularExpression hashPattern(QStringLiteral("^[0-9a-fA-F]{7,64}$"));
    for (const auto& tip : tips)
      if (!hashPattern.match(tip).hasMatch()) throw ProcessError(QStringLiteral("Invalid history snapshot."));
    // Batch validation avoids one child process per branch per page.
    const auto objects = runGit(root, {QStringLiteral("cat-file"), QStringLiteral("--batch-check=%(objecttype)")},
        {}, false, true, (tips.join(u'\n') + u'\n').toUtf8()).split(u'\n');
    if (objects.size() != tips.size() || std::any_of(objects.cbegin(), objects.cend(), [](const QString& type) { return type != QStringLiteral("commit"); }))
      throw ProcessError(QStringLiteral("This history snapshot is no longer available. Refresh the repository."));
  } else if (!reference.isEmpty()) {
    if (!reference.startsWith(QStringLiteral("refs/heads/")) &&
        !reference.startsWith(QStringLiteral("refs/remotes/")))
      throw ProcessError(QStringLiteral("Choose an existing local or remote branch."));
    static_cast<void>(runGit(root, {QStringLiteral("show-ref"), QStringLiteral("--verify"), QStringLiteral("--quiet"), reference}));
    tips.append(runGit(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), reference + QStringLiteral("^{commit}")}));
  } else if (allBranches) {
    tips = runGit(root, {QStringLiteral("rev-parse"), QStringLiteral("--branches"), QStringLiteral("--remotes")}).split(u'\n', Qt::SkipEmptyParts);
    if (!head.isEmpty()) tips.append(head);
    tips.removeDuplicates();
  } else tips.append(head);
  if (tips.isEmpty()) return {{}, head, {}, true};
  const auto anchor = tips.join(u'|');
  const bool topo = topological || tips.size() > 1;
  const auto key = keyFor(anchor);
  const auto size = std::max(boundedLimit, topo ? HistoryCache::topologicalWindow : HistoryCache::dateWindow);
  const auto walk = [&](const QStringList& from, const int skipped) {
    QStringList arguments{QStringLiteral("log")};
    if (topo) arguments.append(QStringLiteral("--topo-order"));
    arguments.append({QStringLiteral("--skip=%1").arg(skipped), QStringLiteral("-n"), QString::number(size),
        QStringLiteral("--no-show-signature"), QStringLiteral("-z"), historyFormat,
        QStringLiteral("--stdin"), QStringLiteral("--")});
    return parseHistoryPage(runGit(root, arguments, {}, false, true, (from.join(u'\n') + u'\n').toUtf8()));
  };
  bool filled = false;
  if (cursor) {
    std::optional<QList<HistoryCommit>> next;
    try {
      // Without tips on its input Git would start at HEAD.
      next = cursor->advance(cursor->queue.isEmpty() ? QList<HistoryCommit>{} : walk(cursor->queue, 0));
    } catch (const ProcessError&) {
      // Retry from the validated snapshot if a queued object disappeared.
    }
    if (next) {
      commits.append(*next);
      filled = cursor->queue.isEmpty() || commits.size() >= boundedLimit;
    } else {
      cursor.reset();
    }
  }
  if (!filled) {
    // The first window, a page without a window before it, or one that the
    // continuation could not fill because it printed mostly repeats.
    commits = walk(tips, boundedSkip);
    // A partial continuation may already have consumed part of this page.
    // Only build a new cursor from a walk whose entire prefix we know.
    cursor.reset();
    if (!topo && boundedSkip == 0 && !commits.isEmpty()) {
      cursor.emplace(commits.constFirst().fullHash);
      if (!cursor->advance(commits)) cursor.reset();
    }
  }
  HistoryCache::Window window{key, head, boundedSkip, std::move(commits), false, {}};
  window.complete = cursor ? cursor->queue.isEmpty() : window.commits.size() < size;
  if (cursor && !window.complete && cursor->found.size() <= HistoryCache::cursorCapacity) window.cursor = std::move(cursor);
  auto page = slice(window, anchor);
  const std::scoped_lock lock(historyCache_->mutex);
  historyCache_->windows.removeIf([&](const HistoryCache::Window& existing) {
    return existing.key == key && existing.start == window.start;
  });
  historyCache_->windows.prepend(std::move(window));
  while (historyCache_->windows.size() > HistoryCache::capacity) historyCache_->windows.removeLast();
  return page;
}

GitService::SearchResult GitService::searchHistory(const QString& repositoryPath, const QString& query,
                                                  const bool allBranches, const QString& reference,
                                                  const int limit, const HistorySearchField field) const {
  const auto needle = query.trimmed();
  if (needle.isEmpty() || field == HistorySearchField::branch) return {};
  const auto bounded = std::clamp(limit, 1, historySearchMaximum);
  const auto root = runGit(repositoryPath,
                           {QStringLiteral("rev-parse"), QStringLiteral("--show-toplevel")});
  QStringList scope;
  if (!reference.isEmpty()) {
    if (!reference.startsWith(QStringLiteral("refs/heads/")) &&
        !reference.startsWith(QStringLiteral("refs/remotes/")))
      throw ProcessError(QStringLiteral("Choose an existing local or remote branch."));
    static_cast<void>(runGit(root, {QStringLiteral("show-ref"), QStringLiteral("--verify"), QStringLiteral("--quiet"), reference}));
    scope.append(reference);
  } else if (allBranches) {
    scope = {QStringLiteral("--branches"), QStringLiteral("--remotes")};
    if (!runGitOrEmpty(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("--quiet"), QStringLiteral("HEAD")}).isEmpty())
      scope.append(QStringLiteral("HEAD"));
  } else {
    if (runGitOrEmpty(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("--quiet"), QStringLiteral("HEAD")}).isEmpty())
      return {};
    scope.append(QStringLiteral("HEAD"));
  }
  // Git ANDs --grep with --author, so message and author matches are two
  // walks merged here by commit time, the order Git walks in. Within a walk
  // the time used never rises, so clock skew cannot reorder it: the matches
  // for one limit are then the first matches for every higher limit.
  struct Match {
    HistoryCommit commit;
    qint64 time{};
  };
  QList<Match> matches;
  const auto collect = [&matches](const QString& logText) {
    auto time = std::numeric_limits<qint64>::max();
    readHistoryRecords(logText, [&](HistoryCommit commit, const qint64 committed) {
      time = std::min(time, committed);
      matches.append(Match{std::move(commit), time});
    });
  };
  // One more than the limit tells whether to truncate.
  const auto walk = [&](const QString& filter) {
    QStringList arguments{QStringLiteral("log"), QStringLiteral("--regexp-ignore-case"), QStringLiteral("--fixed-strings"),
                          filter + needle, QStringLiteral("-n"), QString::number(bounded + 1),
                          QStringLiteral("--no-show-signature"), QStringLiteral("-z"), historyFormat};
    arguments.append(scope);
    arguments.append(QStringLiteral("--"));
    collect(runGit(root, arguments, {}, false, false));
  };
  if (field == HistorySearchField::any || field == HistorySearchField::message) walk(QStringLiteral("--grep="));
  if (field == HistorySearchField::any || field == HistorySearchField::author) walk(QStringLiteral("--author="));
  static const QRegularExpression hashPrefix(QStringLiteral("^[0-9a-fA-F]{4,64}$"));
  if ((field == HistorySearchField::any || field == HistorySearchField::hash) && hashPrefix.match(needle).hasMatch()) {
    const auto hash = runGitOrEmpty(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("--quiet"),
                                           needle + QStringLiteral("^{commit}")});
    if (!hash.isEmpty()) {
      const auto reachableFrom = [&](const QString& tip) {
        try {
          static_cast<void>(runGit(root, {QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"), hash, tip}));
          return true;
        } catch (const ProcessError&) {
          return false;
        }
      };
      bool inScope = false;
      if (!reference.isEmpty()) {
        inScope = reachableFrom(reference);
      } else if (allBranches) {
        inScope = !runGitOrEmpty(root, {QStringLiteral("for-each-ref"), QStringLiteral("--format=%(refname)"),
                                        QStringLiteral("--contains=") + hash,
                                        QStringLiteral("refs/heads/"), QStringLiteral("refs/remotes/")}).isEmpty() ||
                  reachableFrom(QStringLiteral("HEAD"));
      } else {
        inScope = reachableFrom(QStringLiteral("HEAD"));
      }
      if (inScope) {
        collect(runGit(root, {QStringLiteral("log"), QStringLiteral("-n"), QStringLiteral("1"),
                              QStringLiteral("--no-show-signature"), QStringLiteral("-z"), historyFormat, hash, QStringLiteral("--")}));
      }
    }
  }
  std::stable_sort(matches.begin(), matches.end(), [](const Match& left, const Match& right) {
    return left.time > right.time;
  });
  QSet<QString> seen;
  SearchResult result;
  for (auto& match : matches) {
    if (seen.contains(match.commit.fullHash)) continue;
    seen.insert(match.commit.fullHash);
    if (result.commits.size() == bounded) { result.truncated = true; break; }
    result.commits.append(std::move(match.commit));
  }
  return result;
}

QList<ChangedFile> GitService::changedFiles(const QString& root, const QStringList& compareArguments,
                                            qsizetype& added, qsizetype& removed) const {
  auto numstatArguments = compareArguments;
  numstatArguments.append({QStringLiteral("--numstat"), QStringLiteral("-z"), QStringLiteral("--")});
  auto nameStatusArguments = compareArguments;
  nameStatusArguments.append({QStringLiteral("--name-status"), QStringLiteral("-z"), QStringLiteral("--")});
  const auto statuses = parseNameStatus(runGitOrEmpty(root, nameStatusArguments));
  QList<ChangedFile> files;
  added = 0;
  removed = 0;
  for (const auto& record : numstatRecords(runGitOrEmpty(root, numstatArguments))) {
    const auto& filePath = record.path;
    files.push_back({filePath, QFileInfo(filePath).fileName(), displayDirectory(filePath),
                     statuses.value(filePath, FileStatus::modified), record.added, record.removed, record.binary});
    added += record.added;
    removed += record.removed;
  }
  return files;
}

BranchComparison GitService::compareBranches(const QString& repositoryPath, const QString& base,
                                             const QString& compare) const {
  const auto root = runGit(repositoryPath, {QStringLiteral("rev-parse"), QStringLiteral("--show-toplevel")});
  const auto resolve = [this, &root](const QString& ref) {
    if (!ref.startsWith(QStringLiteral("refs/heads/")) && !ref.startsWith(QStringLiteral("refs/remotes/")))
      throw ProcessError(QStringLiteral("Choose an existing local or remote branch."));
    try {
      static_cast<void>(runGit(root, {QStringLiteral("show-ref"), QStringLiteral("--verify"), QStringLiteral("--quiet"), ref}));
      return runGit(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), ref + QStringLiteral("^{commit}")});
    } catch (const ProcessError&) {
      throw ProcessError(QStringLiteral("Choose an existing local or remote branch."));
    }
  };
  BranchComparison result;
  result.base = base;
  result.compare = compare;
  result.baseHash = resolve(base);
  result.compareHash = resolve(compare);
  result.mergeBase = runGitOrEmpty(root, {QStringLiteral("merge-base"), result.baseHash, result.compareHash});
  constexpr int limit = 500;
  const auto side = [&](const QString& include, const QString& exclude) {
    const auto text = runGit(root, {QStringLiteral("log"), QStringLiteral("-n"), QString::number(limit + 1),
        QStringLiteral("--no-show-signature"), QStringLiteral("-z"), historyFormat,
        include, QStringLiteral("^") + exclude, QStringLiteral("--")});
    auto commits = parseHistoryPage(text);
    if (commits.size() > limit) {
      commits.resize(limit);
      result.truncated = true;
    }
    return commits;
  };
  result.ahead = side(result.compareHash, result.baseHash);
  result.behind = side(result.baseHash, result.compareHash);
  // As in a pull request: what compare changed since it left base.
  result.files = changedFiles(root, {QStringLiteral("-c"), QStringLiteral("core.quotepath=false"), QStringLiteral("diff"), QStringLiteral("-M"),
      result.mergeBase.isEmpty() ? result.baseHash : result.mergeBase, result.compareHash}, result.added, result.removed);
  return result;
}

QString GitService::readComparisonFileDiff(const QString& repositoryPath, const QString& from,
                                           const QString& to, const QString& filePath) const {
  const auto root = runGit(repositoryPath, {QStringLiteral("rev-parse"), QStringLiteral("--show-toplevel")});
  const auto fromHash = assertCommitInRepository(root, from);
  const auto toHash = assertCommitInRepository(root, to);
  if (filePath.isEmpty()) throw ProcessError(QStringLiteral("Choose a file to compare."));
  QStringList paths{filePath};
  for (const auto& record : numstatRecords(runGit(root, {QStringLiteral("-c"), QStringLiteral("core.quotepath=false"),
           QStringLiteral("diff"), QStringLiteral("-M"), QStringLiteral("--numstat"), QStringLiteral("-z"), fromHash, toHash, QStringLiteral("--")})))
    if (record.path == filePath && !record.oldPath.isEmpty()) paths.push_back(record.oldPath);
  QStringList arguments{QStringLiteral("-c"), QStringLiteral("core.quotepath=false"), QStringLiteral("diff"), QStringLiteral("-M"),
                        QStringLiteral("--no-ext-diff"), QStringLiteral("--unified=3"), fromHash, toHash, QStringLiteral("--")};
  arguments.append(paths);
  try {
    return runGit(root, arguments, {}, true);
  } catch (const ProcessError& error) {
    if (error.isOutputLimit()) return diffTooLargeMessage();
    throw;
  }
}

CommitDetail GitService::readCommitDetail(const QString& repositoryPath,
                                          const QString& requestedHash,
                                          const int parentIndex) const {
  const auto root = runGit(repositoryPath,
                           {QStringLiteral("rev-parse"), QStringLiteral("--show-toplevel")});
  const auto hash = assertCommitInRepository(root, requestedHash);
  const auto commitRecord = runGit(
      root,
      {QStringLiteral("show"), QStringLiteral("--no-patch"),
       QStringLiteral(
           "--format=%H%x00%h%x00%P%x00%s%x00%b%x00%an%x00%ae%x00%aI%x00%cn%x00%ce%x00%cI%x00%D"),
       QStringLiteral("--no-show-signature"), hash, QStringLiteral("--")});
  const auto fields = commitRecord.split(QChar::Null, Qt::KeepEmptyParts);
  const auto fullHash = fieldAt(fields, 0);
  const auto parents = fieldAt(fields, 2).trimmed().split(u' ', Qt::SkipEmptyParts);
  const auto isRoot = parents.isEmpty();
  const auto parent = comparedParent(parents, parentIndex);

  QStringList compareArguments;
  if (isRoot) {
    compareArguments = {QStringLiteral("diff-tree"), QStringLiteral("--root"),
                        QStringLiteral("-r"), QStringLiteral("--no-commit-id"),
                        QStringLiteral("-M"), fullHash};
  } else {
    compareArguments = {QStringLiteral("diff"), QStringLiteral("-M"), parent, fullHash};
  }

  qsizetype totalAdded = 0;
  qsizetype totalRemoved = 0;
  auto files = changedFiles(root, compareArguments, totalAdded, totalRemoved);

  // The raw commit header shows a signature without asking GPG or SSH to
  // verify it, which would need the user's keyring and trust settings.
  const auto header = runGitOrEmpty(root, {QStringLiteral("cat-file"), QStringLiteral("commit"), fullHash});
  const auto headerEnd = header.indexOf(QStringLiteral("\n\n"));
  const auto headers = header.left(headerEnd < 0 ? header.size() : headerEnd);
  const bool isSigned = headers.contains(QStringLiteral("\ngpgsig ")) || headers.contains(QStringLiteral("\ngpgsig-sha256 "));

  return {fullHash,
          fieldAt(fields, 1),
          fieldAt(fields, 3),
          fieldAt(fields, 4).trimmed(),
          fieldAt(fields, 5),
          fieldAt(fields, 6),
          gitDate(fieldAt(fields, 7)),
          fieldAt(fields, 8),
          fieldAt(fields, 9),
          gitDate(fieldAt(fields, 10)),
          parents,
          splitRefs(fieldAt(fields, 11)),
          isRoot,
          parents.size() > 1,
          std::move(files),
          totalAdded,
          totalRemoved,
          isSigned,
          parentIndex};
}

QString GitService::readCommitFileDiff(const QString& repositoryPath,
                                       const QString& requestedHash,
                                       const QString& filePath,
                                       const int parentIndex) const {
  const auto root = runGit(repositoryPath,
                           {QStringLiteral("rev-parse"), QStringLiteral("--show-toplevel")});
  const auto hash = assertCommitInRepository(root, requestedHash);
  const auto target = filePath;
  if (target.isEmpty()) throw ProcessError(QStringLiteral("Choose a file to compare."));

  const auto parents = runGit(
                           root, {QStringLiteral("show"), QStringLiteral("--no-patch"),
                                  QStringLiteral("--format=%P"), QStringLiteral("--no-show-signature"), hash, QStringLiteral("--")})
                           .trimmed()
                           .split(u' ', Qt::SkipEmptyParts);
  const auto parent = comparedParent(parents, parentIndex);
  QStringList arguments{QStringLiteral("-c"), QStringLiteral("core.quotepath=false")};
  if (parents.isEmpty()) {
    arguments.append({QStringLiteral("diff-tree"), QStringLiteral("--root"),
                      QStringLiteral("-r"), QStringLiteral("--no-commit-id"),
                      QStringLiteral("-M"), QStringLiteral("--no-ext-diff"),
                      QStringLiteral("--unified=3"), QStringLiteral("-p"), hash});
  } else {
    arguments.append({QStringLiteral("diff"), QStringLiteral("-M"),
                      QStringLiteral("--no-ext-diff"), QStringLiteral("--unified=3"),
                      parent, hash});
  }
  auto statsArguments = arguments;
  statsArguments.removeAll(QStringLiteral("-p"));
  statsArguments.removeAll(QStringLiteral("--unified=3"));
  statsArguments.append({QStringLiteral("--numstat"), QStringLiteral("-z"), QStringLiteral("--")});
  QStringList paths{target};
  for (const auto& record : numstatRecords(runGit(root, statsArguments))) {
    if (record.path == target && !record.oldPath.isEmpty()) paths.push_back(record.oldPath);
  }
  arguments.push_back(QStringLiteral("--"));
  arguments.append(paths);
  try {
    return runGit(root, arguments, {}, true);
  } catch (const ProcessError& error) {
    if (error.isOutputLimit()) return diffTooLargeMessage();
    throw;
  }
}

QString GitService::getFileDiff(const QString& repositoryPath, const QString& filePath) const {
  const auto status = runGit(
      repositoryPath,
      {QStringLiteral("-c"), QStringLiteral("core.quotepath=false"), QStringLiteral("status"),
       QStringLiteral("--porcelain=v1"), QStringLiteral("-z"), QStringLiteral("--untracked-files=all"),
       QStringLiteral("--"), filePath});
  if (status.startsWith(QStringLiteral("??"))) {
    QFile file(repositoryPath + u'/' + filePath);
    const QFileInfo info(file);
    if (info.isSymLink()) return QStringLiteral("Symbolic link → %1").arg(info.symLinkTarget());
    if (!info.isFile()) return QStringLiteral("This file type cannot be previewed.");
    if (!file.open(QIODevice::ReadOnly)) {
      throw ProcessError(
          QStringLiteral("%1 could not be read: %2").arg(filePath, file.errorString()));
    }
    if (file.size() > maximumUntrackedStatBytes)
      return QStringLiteral("File is too large to preview (limit: 2 MiB).");
    const auto buffer = file.read(maximumUntrackedStatBytes + 1);
    if (buffer.size() > maximumUntrackedStatBytes)
      return QStringLiteral("File is too large to preview (limit: 2 MiB).");
    if (buffer.contains('\0')) return QStringLiteral("Binary file — preview unavailable");
    if (buffer.isEmpty()) return QStringLiteral("Empty file");
    auto lines = QString::fromUtf8(buffer).split(u'\n', Qt::KeepEmptyParts);
    if (buffer.endsWith('\n')) lines.removeLast();
    QStringList diff{QStringLiteral("--- /dev/null"), QStringLiteral("+++ b/%1").arg(filePath),
                     QStringLiteral("@@ -0,0 +1,%1 @@").arg(lines.size())};
    for (const auto& line : lines) diff.push_back(QStringLiteral("+") + line);
    if (!buffer.endsWith('\n')) diff.push_back(QStringLiteral("\\ No newline at end of file"));
    return diff.join(u'\n');
  }

  const auto head = runGitOrEmpty(repositoryPath,
      {QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("HEAD")});
  QStringList arguments{QStringLiteral("-c"), QStringLiteral("core.quotepath=false"),
                        QStringLiteral("diff"),
                        head.isEmpty() ? QStringLiteral("--cached") : QStringLiteral("HEAD"),
                        QStringLiteral("--no-ext-diff"), QStringLiteral("--unified=3"),
                        QStringLiteral("--"), filePath};
  try {
    return runGit(repositoryPath, arguments, {}, true);
  } catch (const ProcessError& error) {
    // Shown in place of the diff, like the untracked-file limit above.
    if (error.isOutputLimit()) return diffTooLargeMessage();
    throw;
  }
}

FilePreview GitService::readFilePreview(const QString& root, const QString& path, const QString& commit,
                                        const int parentIndex) const {
  FilePreview preview;
  preview.diff = commit.isEmpty() ? getFileDiff(root, path) : readCommitFileDiff(root, commit, path, parentIndex);
  const auto suffix = QFileInfo(path).suffix().toLower();
  if (!QStringList{QStringLiteral("png"), QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("gif"),
      QStringLiteral("bmp"), QStringLiteral("webp")}.contains(suffix)) return preview;
  bool unavailable = false;
  const auto decode = [&unavailable](QByteArray bytes) {
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer);
    const auto size = reader.size();
    if (!size.isValid() || bytes.size() > 10 * 1024 * 1024 || static_cast<qint64>(size.width()) * size.height() > 16 * 1024 * 1024) { unavailable = true; return QImage{}; }
    auto image = reader.read();
    if (image.isNull()) unavailable = true;
    return image;
  };
  const auto blob = [this, &root, &decode, &unavailable](const QString& revision, const QString& file) {
    if (revision.isEmpty()) return QImage{};
    const auto object = runGitOrEmpty(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), revision + u':' + file});
    if (object.isEmpty()) return QImage{};
    const auto size = runGit(root, {QStringLiteral("cat-file"), QStringLiteral("-s"), object}).toLongLong();
    if (size > 10 * 1024 * 1024) { unavailable = true; return QImage{}; }
    ProcessRequest request{gitExecutable(), {QStringLiteral("-C"), root, QStringLiteral("cat-file"), QStringLiteral("blob"), object}};
    request.environment = gitProcessEnvironment();
    request.maximumOutputBytes = 10 * 1024 * 1024;
    return decode(ProcessRunner::run(request).standardOutput);
  };
  QString before;
  QString oldPath = path;
  if (commit.isEmpty()) {
    before = runGitOrEmpty(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("HEAD")});
    // Only paths actually reported by Git may be opened from the worktree.
    const auto records = statusRecords(runGit(root, {QStringLiteral("status"), QStringLiteral("--porcelain=v1"), QStringLiteral("--untracked-files=all"), QStringLiteral("-z")}));
    const auto found = std::find_if(records.cbegin(), records.cend(), [&path](const auto& value) { return value.path == path; });
    if (found != records.cend()) {
      if (!found->oldPath.isEmpty()) oldPath = found->oldPath;
      const QFileInfo info(root + u'/' + path);
      if (!info.isSymLink() && info.isFile() && info.size() <= 10 * 1024 * 1024) {
        QFile file(info.absoluteFilePath());
        if (file.open(QIODevice::ReadOnly)) preview.after = decode(file.read(10 * 1024 * 1024 + 1));
        else unavailable = true;
      } else if (info.exists() || info.isSymLink()) unavailable = true;
    }
  } else {
    const auto detail = readCommitDetail(root, commit, parentIndex);
    before = comparedParent(detail.parents, parentIndex);
    preview.after = blob(detail.fullHash, path);
    if (!before.isEmpty()) {
      for (const auto& record : numstatRecords(runGit(root, {QStringLiteral("diff"), QStringLiteral("-M"),
          QStringLiteral("--numstat"), QStringLiteral("-z"), before, detail.fullHash, QStringLiteral("--")})))
        if (record.path == path && !record.oldPath.isEmpty()) oldPath = record.oldPath;
    }
  }
  preview.before = blob(before, oldPath);
  if (unavailable) {
    preview.before = {}; preview.after = {};
    preview.diff = QStringLiteral("Image preview unavailable: existing content is unreadable, unsupported, or exceeds the image preview limits.\n\n") + preview.diff;
  }
  return preview;
}

bool GitService::isSshRemote(const QString& remote) {
  const auto value = remote.trimmed();
  if (value.startsWith(QStringLiteral("ssh://"), Qt::CaseInsensitive)) return true;
  if (value.contains(QStringLiteral("://"))) return false;
  static const QRegularExpression scpLike(QStringLiteral(R"(^[^-@\s:/\\][^@\s:/\\]*@[^@:\s/\\]+:)"));
  static const QRegularExpression windowsDrive(QStringLiteral(R"(^[a-zA-Z]:[\\/])"));
  return scpLike.match(value).hasMatch() && !windowsDrive.match(value).hasMatch();
}

QString GitService::originRemoteUrl(const QString& repositoryPath, const bool forPush) const {
  QStringList arguments{QStringLiteral("remote"), QStringLiteral("get-url")};
  if (forPush) arguments.append({QStringLiteral("--push"), QStringLiteral("--all")});
  arguments.append(QStringLiteral("origin"));
  const auto remote = runGitOrEmpty(repositoryPath, arguments);
  if (forPush && remote.contains(u'\n'))
    throw ProcessError(QStringLiteral("Origin has multiple push URLs. Configure one push URL before pushing from Relay."));
  return remote;
}

QStringList GitService::expandedChangedPaths(const QString& root, const QStringList& paths) const {
  const auto records = statusRecords(runGit(root, {QStringLiteral("status"), QStringLiteral("--porcelain=v1"),
      QStringLiteral("-z"), QStringLiteral("--untracked-files=all")}));
  QStringList expanded;
  for (const auto& path : paths) {
    const auto found = std::find_if(records.cbegin(), records.cend(), [&path](const auto& record) { return record.path == path; });
    if (found == records.cend()) throw ProcessError(QStringLiteral("A selected file is no longer changed."));
    expanded.append(path);
    if (found->code.contains(u'R') && !found->oldPath.isEmpty()) expanded.append(found->oldPath);
  }
  expanded.removeDuplicates();
  return expanded;
}

QStringList GitService::parseCoAuthors(const QString& text, const QString& committerEmail) {
  static const QRegularExpression separator(QStringLiteral("[,\\n\\r]"));
  static const QRegularExpression pattern(QStringLiteral(R"(^([^<>@:\x00-\x1f]+?)\s*<([^<>\s@\x00-\x1f]+@[^<>\s@\x00-\x1f]+)>$)"));
  QStringList result;
  QStringList emails;
  for (auto entry : text.split(separator, Qt::SkipEmptyParts)) {
    entry = entry.trimmed();
    if (entry.isEmpty()) continue;
    const auto match = pattern.match(entry);
    if (!match.hasMatch() || match.captured(1).trimmed().isEmpty())
      throw ProcessError(QStringLiteral("Write each co-author as Name <email>: %1").arg(entry.left(80)));
    const auto email = match.captured(2).toLower();
    if (email == committerEmail.toLower() || emails.contains(email)) continue;
    emails.append(email);
    result.append(QStringLiteral("%1 <%2>").arg(match.captured(1).trimmed(), match.captured(2)));
  }
  return result;
}

void GitService::commitFiles(const QString& repositoryPath, const QStringList& files,
                             const QString& summary, const QString& description,
                             const Account& account, const QStringList& coAuthors) const {
  requireIdle(repositoryPath);
  // Values arrive already parsed; parse again so no caller can add a
  // malformed or multi-line trailer.
  const auto trailers = parseCoAuthors(coAuthors.join(u','), account.email);
  if (files.isEmpty()) throw ProcessError(QStringLiteral("Select at least one changed file."));
  if (summary.trimmed().isEmpty()) throw ProcessError(QStringLiteral("Enter a commit summary."));

  const auto records = statusRecords(runGit(repositoryPath,
      {QStringLiteral("status"), QStringLiteral("--porcelain=v1"), QStringLiteral("-z"),
       QStringLiteral("--untracked-files=all")}));
  QStringList selectedPaths = files;
  QStringList pathsToAdd;
  for (const auto& path : files) {
    const auto record = std::find_if(records.cbegin(), records.cend(),
        [&path](const auto& value) { return value.path == path; });
    if (record == records.cend())
      throw ProcessError(QStringLiteral("The selected file is no longer changed: %1").arg(path));
    if (record->code.contains(u'R') && !record->oldPath.isEmpty())
      selectedPaths.push_back(record->oldPath);
    // A staged deletion has no index entry left for git add to match.
    if (!record->code.startsWith(u'D') || QFileInfo::exists(repositoryPath + u'/' + path))
      pathsToAdd.push_back(path);
  }
  selectedPaths.removeDuplicates();
  if (!pathsToAdd.isEmpty()) {
    QStringList addArguments{QStringLiteral("add"), QStringLiteral("--")};
    addArguments.append(pathsToAdd);
    static_cast<void>(runGit(repositoryPath, addArguments));
  }

  QStringList arguments{QStringLiteral("-c"), QStringLiteral("user.name=%1").arg(account.name),
                        QStringLiteral("-c"), QStringLiteral("user.email=%1").arg(account.email),
                        QStringLiteral("commit"), QStringLiteral("--only")};
  arguments.append({QStringLiteral("-m"), summary.trimmed()});
  if (!description.trimmed().isEmpty()) {
    arguments.append({QStringLiteral("-m"), description.trimmed()});
  }
  for (const auto& coAuthor : trailers) arguments.append(QStringLiteral("--trailer=Co-authored-by: ") + coAuthor);
  arguments.push_back(QStringLiteral("--"));
  arguments.append(selectedPaths);

  QProcessEnvironment environment;
  environment.insert(QStringLiteral("GIT_AUTHOR_NAME"), account.name);
  environment.insert(QStringLiteral("GIT_AUTHOR_EMAIL"), account.email);
  environment.insert(QStringLiteral("GIT_COMMITTER_NAME"), account.name);
  environment.insert(QStringLiteral("GIT_COMMITTER_EMAIL"), account.email);
  addSigningConfiguration(environment, account);
  static_cast<void>(runGit(repositoryPath, arguments, environment));
}

void GitService::addSigningConfiguration(QProcessEnvironment& environment, const Account& account) {
  if (account.signingKey.isEmpty()) return;
  bool ok = false;
  auto index = QProcessEnvironment::systemEnvironment().value(QStringLiteral("GIT_CONFIG_COUNT")).toInt(&ok);
  if (!ok || index < 0) index = 0;
  const QList<QPair<QString, QString>> settings{
      {QStringLiteral("gpg.format"), QStringLiteral("ssh")},
      {QStringLiteral("user.signingkey"), account.signingKey},
      {QStringLiteral("commit.gpgsign"), QStringLiteral("true")},
  };
  for (const auto& [key, value] : settings) {
    environment.insert(QStringLiteral("GIT_CONFIG_KEY_%1").arg(index), key);
    environment.insert(QStringLiteral("GIT_CONFIG_VALUE_%1").arg(index), value);
    ++index;
  }
  environment.insert(QStringLiteral("GIT_CONFIG_COUNT"), QString::number(index));
}

QString GitService::githubCredentialHelper() {
  // Git may rewrite a URL or follow a redirect. Gate credentials on the host
  // Git actually asks for, and keep all account values out of shell source.
  // Git passes the host with the URL's own case, so match it case-insensitively
  // in plain shell, which behaves the same in Git for Windows' sh.
  return QStringLiteral(
      "!f() { [ \"$1\" = get ] || return 0; protocol=; host=; while IFS='=' read -r key value; do "
      "case \"$key\" in protocol) protocol=$value;; host) host=$value;; esac; done; "
      "[ \"$protocol\" = https ] || return 0; "
      "case \"$host\" in [Gg][Ii][Tt][Hh][Uu][Bb].[Cc][Oo][Mm]) "
      "printf '%s\\n' \"username=$RELAY_GIT_USERNAME\" \"password=$RELAY_GIT_TOKEN\";; esac; }; f");
}

void GitService::fetchOrigin(const QString& repositoryPath, const QString& token,
                             const QString& handle, const QString& sshCommand, const bool allBranches) const {
  const auto remote = originRemoteUrl(repositoryPath);
  if (remote.isEmpty()) {
    throw ProcessError(QStringLiteral("This repository does not have an origin remote."));
  }

  QStringList arguments;
  auto environment = sshEnvironment(sshCommand, remote);
  environment.insert(QStringLiteral("GIT_TERMINAL_PROMPT"), QStringLiteral("0"));
  static const QRegularExpression githubHttps(QStringLiteral(R"(^https://github\.com/)"),
                                               QRegularExpression::CaseInsensitiveOption);
  if (!token.isEmpty() && githubHttps.match(remote).hasMatch()) {
    const auto username = handle.isEmpty() ? QStringLiteral("x-access-token") : handle;
    arguments.append(
        {QStringLiteral("-c"), QStringLiteral("credential.helper="), QStringLiteral("-c"),
         QStringLiteral("credential.helper=") + githubCredentialHelper()});
    environment.insert(QStringLiteral("RELAY_GIT_TOKEN"), token);
    environment.insert(QStringLiteral("RELAY_GIT_USERNAME"), username);
  }
  arguments.append({QStringLiteral("fetch"), QStringLiteral("--progress"), QStringLiteral("origin")});
  if (allBranches)
    arguments.append({QStringLiteral("--no-prune"), QStringLiteral("+refs/heads/*:refs/remotes/origin/*")});
  else arguments.append(QStringLiteral("--prune"));
  static_cast<void>(runGitTransfer(repositoryPath, arguments, environment));
}

void GitService::pushOrigin(const QString& repositoryPath, const QString& token,
                            const QString& handle, const QString& sshCommand,
                            const QString& forceExpected) const {
  const auto remote = originRemoteUrl(repositoryPath, true);
  if (remote.isEmpty()) {
    throw ProcessError(QStringLiteral("This repository does not have an origin remote."));
  }
  const auto branch =
      runGit(repositoryPath, {QStringLiteral("branch"), QStringLiteral("--show-current")});
  if (branch.isEmpty()) throw ProcessError(QStringLiteral("Switch to a branch before pushing."));
  if (!forceExpected.isEmpty()) {
    static const QRegularExpression fullHash(QStringLiteral(R"(^([0-9a-f]{40}|[0-9a-f]{64})$)"));
    if (!fullHash.match(forceExpected).hasMatch()) throw ProcessError(QStringLiteral("Invalid commit hash."));
    // The lease is the tip the user reviewed. If a fetch has moved the
    // tracking branch since, they have not seen what would be overwritten.
    const auto tracking = runGitOrEmpty(repositoryPath, {QStringLiteral("rev-parse"), QStringLiteral("--verify"),
        QStringLiteral("--quiet"), QStringLiteral("refs/remotes/origin/") + branch});
    if (tracking != forceExpected)
      throw ProcessError(QStringLiteral("origin/%1 changed since you confirmed. Review it and force push again.").arg(branch));
  }

  QStringList arguments;
  auto environment = sshEnvironment(sshCommand, remote);
  environment.insert(QStringLiteral("GIT_TERMINAL_PROMPT"), QStringLiteral("0"));
  static const QRegularExpression githubHttps(QStringLiteral(R"(^https://github\.com/)"),
                                               QRegularExpression::CaseInsensitiveOption);
  if (!token.isEmpty() && githubHttps.match(remote).hasMatch()) {
    const auto username = handle.isEmpty() ? QStringLiteral("x-access-token") : handle;
    arguments.append(
        {QStringLiteral("-c"), QStringLiteral("credential.helper="), QStringLiteral("-c"),
         QStringLiteral("credential.helper=") + githubCredentialHelper()});
    environment.insert(QStringLiteral("RELAY_GIT_TOKEN"), token);
    environment.insert(QStringLiteral("RELAY_GIT_USERNAME"), username);
  }
  arguments.append({QStringLiteral("push"), QStringLiteral("--progress"), QStringLiteral("--set-upstream")});
  if (forceExpected.isEmpty()) {
    arguments.append({QStringLiteral("origin"), QStringLiteral("HEAD")});
    static_cast<void>(runGitTransfer(repositoryPath, arguments, environment));
    return;
  }
  const auto target = QStringLiteral("refs/heads/") + branch;
  arguments.append({QStringLiteral("--force-with-lease=%1:%2").arg(target, forceExpected),
                    QStringLiteral("origin"), QStringLiteral("HEAD:") + target});
  try {
    static_cast<void>(runGitTransfer(repositoryPath, arguments, environment));
  } catch (const ProcessError& failure) {
    if (!failure.qMessage().contains(QStringLiteral("stale info")) &&
        !failure.result().standardError.contains("stale info")) throw;
    throw ProcessError(QStringLiteral("origin/%1 has new commits since your last fetch. Fetch origin and review them before force pushing.").arg(branch));
  }
}

QStringList GitService::originTransport(const QString& remote, const QString& token, const QString& handle,
                                        const QString& sshCommand, QProcessEnvironment& environment) const {
  environment = sshEnvironment(sshCommand, remote);
  environment.insert(QStringLiteral("GIT_TERMINAL_PROMPT"), QStringLiteral("0"));
  static const QRegularExpression githubHttps(QStringLiteral(R"(^https://github\.com/)"),
                                               QRegularExpression::CaseInsensitiveOption);
  if (token.isEmpty() || !githubHttps.match(remote).hasMatch()) return {};
  environment.insert(QStringLiteral("RELAY_GIT_TOKEN"), token);
  environment.insert(QStringLiteral("RELAY_GIT_USERNAME"), handle.isEmpty() ? QStringLiteral("x-access-token") : handle);
  return {QStringLiteral("-c"), QStringLiteral("credential.helper="), QStringLiteral("-c"),
          QStringLiteral("credential.helper=") + githubCredentialHelper()};
}

namespace {
void requireTagName(const QString& tag) {
  static const QRegularExpression invalid(QStringLiteral(R"([\x00-\x20~^:?*\[\\]|\.\.|@\{|^-|^/|/$|\.lock$|^\.|/\.)"));
  if (tag.isEmpty() || invalid.match(tag).hasMatch()) throw ProcessError(QStringLiteral("Choose a valid tag name."));
}
}  // namespace

QList<QPair<QString, QString>> GitService::listOriginTags(const QString& repositoryPath, const QString& token,
                                                          const QString& handle, const QString& sshCommand) const {
  const auto remote = originRemoteUrl(repositoryPath);
  if (remote.isEmpty()) throw ProcessError(QStringLiteral("This repository does not have an origin remote."));
  QProcessEnvironment environment;
  auto arguments = originTransport(remote, token, handle, sshCommand, environment);
  arguments.append({QStringLiteral("ls-remote"), QStringLiteral("--tags"), QStringLiteral("--refs"), QStringLiteral("origin")});
  QList<QPair<QString, QString>> tags;
  static const QRegularExpression line(QStringLiteral(R"(^([0-9a-f]{40}|[0-9a-f]{64})\trefs/tags/(.+)$)"));
  for (const auto& entry : runGit(repositoryPath, arguments, environment).split(u'\n', Qt::SkipEmptyParts)) {
    const auto match = line.match(entry);
    if (match.hasMatch()) tags.append({match.captured(2), match.captured(1)});
  }
  std::sort(tags.begin(), tags.end());
  return tags;
}

void GitService::pushOriginTag(const QString& repositoryPath, const QString& tag, const QString& token,
                               const QString& handle, const QString& sshCommand) const {
  requireTagName(tag);
  const auto remote = originRemoteUrl(repositoryPath, true);
  if (remote.isEmpty()) throw ProcessError(QStringLiteral("This repository does not have an origin remote."));
  if (runGitOrEmpty(repositoryPath, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("--quiet"),
                                     QStringLiteral("refs/tags/") + tag}).isEmpty())
    throw ProcessError(QStringLiteral("Choose an existing local tag."));
  QProcessEnvironment environment;
  auto arguments = originTransport(remote, token, handle, sshCommand, environment);
  const auto ref = QStringLiteral("refs/tags/") + tag;
  arguments.append({QStringLiteral("push"), QStringLiteral("origin"), ref + u':' + ref});
  try {
    static_cast<void>(runGit(repositoryPath, arguments, environment));
  } catch (const ProcessError& failure) {
    if (!failure.qMessage().contains(QStringLiteral("already exists")) && !failure.result().standardError.contains("already exists")) throw;
    throw ProcessError(QStringLiteral("Origin already has a different tag %1. Delete it on origin first if it should be replaced.").arg(tag));
  }
}

void GitService::deleteOriginTag(const QString& repositoryPath, const QString& tag, const QString& expected,
                                 const QString& token, const QString& handle, const QString& sshCommand) const {
  requireTagName(tag);
  static const QRegularExpression fullHash(QStringLiteral(R"(^([0-9a-f]{40}|[0-9a-f]{64})$)"));
  if (!fullHash.match(expected).hasMatch()) throw ProcessError(QStringLiteral("Invalid object id."));
  const auto remote = originRemoteUrl(repositoryPath, true);
  if (remote.isEmpty()) throw ProcessError(QStringLiteral("This repository does not have an origin remote."));
  QProcessEnvironment environment;
  auto arguments = originTransport(remote, token, handle, sshCommand, environment);
  const auto ref = QStringLiteral("refs/tags/") + tag;
  arguments.append({QStringLiteral("push"), QStringLiteral("--force-with-lease=%1:%2").arg(ref, expected),
                    QStringLiteral("origin"), u':' + ref});
  try {
    static_cast<void>(runGit(repositoryPath, arguments, environment));
  } catch (const ProcessError& failure) {
    if (!failure.qMessage().contains(QStringLiteral("stale info")) && !failure.result().standardError.contains("stale info")) throw;
    throw ProcessError(QStringLiteral("Tag %1 changed on origin since it was listed. List the tags again before deleting it.").arg(tag));
  }
}

void GitService::deleteOriginBranch(const QString& repositoryPath, const QString& branch, const QString& expected,
                                    const QString& token, const QString& handle, const QString& sshCommand) const {
  const auto remote = originRemoteUrl(repositoryPath, true);
  if (remote.isEmpty()) throw ProcessError(QStringLiteral("This repository does not have an origin remote."));
  static const QRegularExpression fullHash(QStringLiteral(R"(^([0-9a-f]{40}|[0-9a-f]{64})$)"));
  if (!fullHash.match(expected).hasMatch()) throw ProcessError(QStringLiteral("Invalid commit hash."));
  const auto tracking = QStringLiteral("refs/remotes/origin/") + branch;
  if (branch.isEmpty() || branch.startsWith(u'-')) throw ProcessError(QStringLiteral("Choose an existing branch on origin."));
  try {
    static_cast<void>(runGit(repositoryPath, {QStringLiteral("check-ref-format"), QStringLiteral("refs/heads/") + branch}));
  } catch (const ProcessError&) {
    throw ProcessError(QStringLiteral("Choose an existing branch on origin."));
  }
  const auto tip = runGitOrEmpty(repositoryPath, {QStringLiteral("rev-parse"), QStringLiteral("--verify"),
                                                  QStringLiteral("--quiet"), tracking});
  if (tip.isEmpty()) throw ProcessError(QStringLiteral("Choose an existing branch on origin."));
  if (tip != expected)
    throw ProcessError(QStringLiteral("origin/%1 changed since you confirmed. Review it and delete it again.").arg(branch));
  if (runGitOrEmpty(repositoryPath, {QStringLiteral("symbolic-ref"), QStringLiteral("--quiet"),
                                     QStringLiteral("refs/remotes/origin/HEAD")}) == tracking)
    throw ProcessError(QStringLiteral("%1 is origin's default branch. Change the default on the server before deleting it.").arg(branch));

  QProcessEnvironment environment;
  auto arguments = originTransport(remote, token, handle, sshCommand, environment);
  const auto target = QStringLiteral("refs/heads/") + branch;
  arguments.append({QStringLiteral("push"), QStringLiteral("--force-with-lease=%1:%2").arg(target, expected),
                    QStringLiteral("origin"), QStringLiteral(":") + target});
  try {
    static_cast<void>(runGit(repositoryPath, arguments, environment));
  } catch (const ProcessError& failure) {
    if (!failure.qMessage().contains(QStringLiteral("stale info")) &&
        !failure.result().standardError.contains("stale info")) throw;
    throw ProcessError(QStringLiteral("origin/%1 has new commits since your last fetch. Fetch origin and review them before deleting it.").arg(branch));
  }
}

Repository GitService::cloneRepository(const QString& remoteUrl, const QString& destinationPath,
                                       const QString& token, const QString& handle,
                                       const QString& sshCommand) const {
  QStringList arguments;
  auto environment = sshEnvironment(sshCommand, remoteUrl);
  environment.insert(QStringLiteral("GIT_TERMINAL_PROMPT"), QStringLiteral("0"));
  static const QRegularExpression githubHttps(QStringLiteral(R"(^https://github\.com/)"),
                                               QRegularExpression::CaseInsensitiveOption);
  if (!token.isEmpty() && githubHttps.match(remoteUrl).hasMatch()) {
    const auto username = handle.isEmpty() ? QStringLiteral("x-access-token") : handle;
    arguments.append(
        {QStringLiteral("-c"), QStringLiteral("credential.helper="), QStringLiteral("-c"),
         QStringLiteral("credential.helper=") + githubCredentialHelper()});
    environment.insert(QStringLiteral("RELAY_GIT_TOKEN"), token);
    environment.insert(QStringLiteral("RELAY_GIT_USERNAME"), username);
  }
  arguments.append({QStringLiteral("clone"), QStringLiteral("--progress"), QStringLiteral("--"),
                    remoteUrl, destinationPath});
  static_cast<void>(runGitTransfer({}, arguments, environment,
                                    QFileInfo(destinationPath).absolutePath()));
  return readRepository(destinationPath);
}

void GitService::switchBranch(const QString& repositoryPath, const QString& branch) const {
  requireIdle(repositoryPath);
  if (branch.isEmpty() || branch.startsWith(u'-')) {
    throw ProcessError(QStringLiteral("Invalid branch name."));
  }
  static_cast<void>(runGit(repositoryPath, {QStringLiteral("show-ref"), QStringLiteral("--verify"),
      QStringLiteral("--quiet"), QStringLiteral("refs/heads/") + branch}));
  static_cast<void>(
      runGit(repositoryPath, {QStringLiteral("switch"), QStringLiteral("--no-guess"), branch}));
}

void GitService::createBranch(const QString& repositoryPath, const QString& branch, const QString& startPoint) const {
  requireIdle(repositoryPath);
  if (branch.isEmpty() || branch.startsWith(u'-'))
    throw ProcessError(QStringLiteral("Enter a valid branch name."));
  static_cast<void>(runGit(repositoryPath, {QStringLiteral("check-ref-format"),
      QStringLiteral("refs/heads/") + branch}));
  QStringList arguments{QStringLiteral("switch"), QStringLiteral("--create"), branch};
  if (!startPoint.isEmpty()) {
    if (!startPoint.startsWith(QStringLiteral("refs/heads/")) && !startPoint.startsWith(QStringLiteral("refs/remotes/")))
      throw ProcessError(QStringLiteral("Choose an existing branch as the starting point."));
    static_cast<void>(runGit(repositoryPath, {QStringLiteral("show-ref"), QStringLiteral("--verify"), QStringLiteral("--quiet"), startPoint}));
    // Resolve to an immutable commit, without creating an implicit upstream binding.
    arguments.append(runGit(repositoryPath, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), startPoint + QStringLiteral("^{commit}")}));
  }
  static_cast<void>(runGit(repositoryPath, arguments));
}

QString GitService::pullOrigin(const QString& repositoryPath, const QString& token,
                               const QString& handle, const QString& sshCommand) const {
  requireIdle(repositoryPath);
  const auto upstream = runGitOrEmpty(repositoryPath, {QStringLiteral("rev-parse"),
      QStringLiteral("--abbrev-ref"), QStringLiteral("--symbolic-full-name"), QStringLiteral("@{upstream}")});
  if (!upstream.startsWith(QStringLiteral("origin/")))
    throw ProcessError(QStringLiteral("Select a branch tracking origin before pulling."));
  fetchOrigin(repositoryPath, token, handle, sshCommand);
  if (runGitOrEmpty(repositoryPath, {QStringLiteral("rev-parse"), QStringLiteral("--verify"),
                                     QStringLiteral("--quiet"), QStringLiteral("@{upstream}")}).isEmpty()) {
    throw ProcessError(QStringLiteral("The remote branch %1 no longer exists on origin.").arg(upstream));
  }
  const auto isAncestor = [&](const QString& ancestor, const QString& descendant) {
    try {
      static_cast<void>(runGit(repositoryPath, {QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"),
          ancestor, descendant}));
      return true;
    } catch (const ProcessError&) {
      return false;
    }
  };
  // Nothing to pull when origin has nothing this branch lacks.
  if (isAncestor(QStringLiteral("@{upstream}"), QStringLiteral("HEAD"))) return {};
  if (!isAncestor(QStringLiteral("HEAD"), QStringLiteral("@{upstream}")))
    return QStringLiteral("refs/remotes/") + upstream;
  try {
    static_cast<void>(runGit(repositoryPath, {QStringLiteral("merge"), QStringLiteral("--ff-only"),
        QStringLiteral("--no-edit"), QStringLiteral("@{upstream}")}));
  } catch (const ProcessError& error) {
    throw ProcessError(QStringLiteral("Could not fast-forward this branch. Commit or stash conflicting local changes before pulling. %1").arg(error.qMessage()));
  }
  return {};
}

}  // namespace relay
