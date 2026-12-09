#include "relay/process_runner.hpp"
#include "relay/runtime_check.hpp"

#include <algorithm>
#include <QElapsedTimer>
#include <QFileInfo>

namespace relay {
namespace {

QString bestError(const ProcessResult& result, const QString& fallback) {
  const auto bytes = result.standardError.isEmpty() ? result.standardOutput : result.standardError;
  const auto detail = QString::fromUtf8(bytes).trimmed();
  return detail.isEmpty() ? fallback : detail;
}

QString idleMessage(const QString& program, const int milliseconds) {
  return QStringLiteral("%1 received nothing for %2 seconds and was stopped. Check the network connection and try again.")
      .arg(QFileInfo(program).completeBaseName(), QString::number(milliseconds / 1000));
}

}  // namespace

ProcessError::ProcessError(QString message, ProcessResult result)
    : std::runtime_error(message.toStdString()), message_(std::move(message)), result_(std::move(result)) {}

const QString& ProcessError::qMessage() const noexcept { return message_; }

QString ProcessError::outputLimitMessage() {
  return QStringLiteral("Process output exceeded the limit. Narrow the requested diff or history.");
}

bool ProcessError::isOutputLimit() const noexcept { return message_ == outputLimitMessage(); }
const ProcessResult& ProcessError::result() const noexcept { return result_; }

ProcessResult ProcessRunner::run(const ProcessRequest& request) {
  QProcess process;
  process.setProgram(request.program);
  process.setArguments(request.arguments);
  process.setProcessEnvironment(request.environment);
  if (!request.workingDirectory.isEmpty()) process.setWorkingDirectory(request.workingDirectory);
  process.setProcessChannelMode(QProcess::SeparateChannels);
  process.start(QIODevice::ReadWrite);

  if (!process.waitForStarted()) {
    const auto name = QFileInfo(request.program).baseName().toLower();
    if (name == QStringLiteral("git") || name == QStringLiteral("gh")) {
      const auto tool = name == QStringLiteral("git") ? RuntimeTool::git : RuntimeTool::githubCli;
      throw ProcessError(QStringLiteral("%1 could not start. %2")
          .arg(name == QStringLiteral("git") ? QStringLiteral("Git") : QStringLiteral("GitHub CLI"),
               runtimeInstallHelp(tool)));
    }
    throw ProcessError(QStringLiteral("%1 could not start: %2").arg(request.program, process.errorString()));
  }

  if (!request.standardInput.isEmpty()) process.write(request.standardInput);
  process.closeWriteChannel();

  ProcessResult result;
  QElapsedTimer elapsed;
  elapsed.start();
  QElapsedTimer quiet;
  quiet.start();
  const auto drain = [&] {
    const auto output = process.readAllStandardOutput();
    const auto error = process.readAllStandardError();
    if (!output.isEmpty() || !error.isEmpty()) quiet.restart();
    const auto used = result.standardOutput.size() + result.standardError.size();
    const auto available = std::max<qsizetype>(0, request.maximumOutputBytes - used);
    if (output.size() > available || error.size() > available - output.size()) {
      process.kill();
      process.waitForFinished(2000);
      throw ProcessError(ProcessError::outputLimitMessage());
    }
    result.standardOutput.append(output);
    result.standardError.append(error);
  };
  while (process.state() != QProcess::NotRunning) {
    if (!process.waitForReadyRead(50) && process.error() != QProcess::Timedout &&
        process.state() != QProcess::NotRunning) {
      process.waitForFinished(50);
    }
    drain();
    if (request.timeoutMilliseconds > 0 && elapsed.elapsed() >= request.timeoutMilliseconds &&
        process.state() != QProcess::NotRunning) {
      process.kill();
      process.waitForFinished(2000);
      throw ProcessError(QStringLiteral("%1 timed out.").arg(request.program), std::move(result));
    }
    if (request.idleTimeoutMilliseconds > 0 && quiet.elapsed() >= request.idleTimeoutMilliseconds &&
        process.state() != QProcess::NotRunning) {
      process.kill();
      process.waitForFinished(2000);
      throw ProcessError(idleMessage(request.program, request.idleTimeoutMilliseconds), std::move(result));
    }
  }
  drain();
  result.exitCode = process.exitCode();
  result.exitStatus = process.exitStatus();
  if (result.exitStatus != QProcess::NormalExit || result.exitCode != 0) {
    throw ProcessError(bestError(result, QStringLiteral("%1 exited with code %2.").arg(request.program).arg(result.exitCode)), result);
  }
  return result;
}

AsyncProcess::AsyncProcess(QObject* parent) : QObject(parent) {
  timeout_.setSingleShot(true);
  connect(&timeout_, &QTimer::timeout, this, [this] {
    if (!isRunning()) return;
    timedOut_ = true;
    process_.kill();
  });
  idleTimeout_.setSingleShot(true);
  connect(&idleTimeout_, &QTimer::timeout, this, [this] {
    if (!isRunning()) return;
    idle_ = true;
    process_.kill();
  });
  connect(&process_, &QProcess::readyReadStandardOutput, this, [this] {
    if (idleTimeoutMilliseconds_ > 0) idleTimeout_.start(idleTimeoutMilliseconds_);
    const auto value = process_.readAllStandardOutput();
    const auto remaining = std::max<qsizetype>(0, maximumOutputBytes_ - standardOutput_.size() - standardError_.size());
    if (value.size() > remaining) {
      outputLimitExceeded_ = true;
      timeout_.stop();
      idleTimeout_.stop();
      process_.kill();
      return;
    }
    standardOutput_.append(value);
    emit outputAvailable(QString::fromUtf8(value));
  });
  connect(&process_, &QProcess::readyReadStandardError, this, [this] {
    if (idleTimeoutMilliseconds_ > 0) idleTimeout_.start(idleTimeoutMilliseconds_);
    const auto value = process_.readAllStandardError();
    const auto remaining = std::max<qsizetype>(0, maximumOutputBytes_ - standardOutput_.size() - standardError_.size());
    if (value.size() > remaining) {
      outputLimitExceeded_ = true;
      timeout_.stop();
      idleTimeout_.stop();
      process_.kill();
      return;
    }
    standardError_.append(value);
    emit outputAvailable(QString::fromUtf8(value));
  });
  connect(&process_, &QProcess::errorOccurred, this, [this](const QProcess::ProcessError error) {
    if (error == QProcess::FailedToStart) emit failed(process_.errorString());
  });
  connect(&process_, &QProcess::finished, this, [this](const int code, const QProcess::ExitStatus status) {
    timeout_.stop();
    idleTimeout_.stop();
    const auto trailingOut = process_.readAllStandardOutput();
    const auto trailingErr = process_.readAllStandardError();
    if (canceled_) return;
    if (outputLimitExceeded_ ||
        trailingOut.size() + trailingErr.size() >
            std::max<qsizetype>(0, maximumOutputBytes_ - standardOutput_.size() - standardError_.size())) {
      emit failed(ProcessError::outputLimitMessage());
      return;
    }
    standardOutput_.append(trailingOut);
    standardError_.append(trailingErr);
    const ProcessResult result{code, status, standardOutput_, standardError_};
    if (timedOut_) emit failed(QStringLiteral("%1 timed out.").arg(program_));
    else if (idle_) emit failed(idleMessage(program_, idleTimeoutMilliseconds_));
    else if (status != QProcess::NormalExit || code != 0) emit failed(bestError(result, QStringLiteral("Process failed.")));
    else emit completed(result);
  });
}

AsyncProcess::~AsyncProcess() {
  if (isRunning()) {
    process_.kill();
    process_.waitForFinished(2000);
  }
}

void AsyncProcess::start(const ProcessRequest& request) {
  if (isRunning()) throw std::logic_error("AsyncProcess is already running");
  standardOutput_.clear();
  standardError_.clear();
  canceled_ = false;
  timedOut_ = false;
  outputLimitExceeded_ = false;
  idle_ = false;
  idleTimeoutMilliseconds_ = request.idleTimeoutMilliseconds;
  program_ = request.program;
  maximumOutputBytes_ = request.maximumOutputBytes;
  process_.setProgram(request.program);
  process_.setArguments(request.arguments);
  process_.setProcessEnvironment(request.environment);
  process_.setWorkingDirectory(request.workingDirectory);
  process_.start(QIODevice::ReadWrite);
  if (!request.standardInput.isEmpty()) process_.write(request.standardInput);
  process_.closeWriteChannel();
  if (request.timeoutMilliseconds > 0) timeout_.start(request.timeoutMilliseconds);
  if (idleTimeoutMilliseconds_ > 0) idleTimeout_.start(idleTimeoutMilliseconds_);
}

void AsyncProcess::cancel() {
  if (!isRunning()) return;
  canceled_ = true;
  timeout_.stop();
  idleTimeout_.stop();
  process_.kill();
  emit failed(QStringLiteral("Operation canceled."));
}

bool AsyncProcess::isRunning() const { return process_.state() != QProcess::NotRunning; }

}  // namespace relay
