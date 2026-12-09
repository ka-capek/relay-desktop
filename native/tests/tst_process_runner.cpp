#include "relay/process_runner.hpp"

#include <QElapsedTimer>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QTest>

class ProcessRunnerTest final : public QObject {
  Q_OBJECT

 private slots:
  void providesInputAndClosesThePipe() {
    relay::ProcessRequest request{QStringLiteral("git"), {QStringLiteral("hash-object"), QStringLiteral("--stdin")}};
    request.standardInput = QByteArrayLiteral("hello\n");
    const auto result = relay::ProcessRunner::run(request);
    QCOMPARE(result.standardOutput.trimmed(), QByteArrayLiteral("ce013625030ba8dba906f756967f9e9ca394464a"));
  }

  void oversizedOutputFailsInsteadOfReturningTruncatedSuccess() {
#ifdef Q_OS_WIN
    relay::ProcessRequest request{QStringLiteral("cmd.exe"), {QStringLiteral("/C"), QStringLiteral("echo too-long")}};
#else
    relay::ProcessRequest request{QStringLiteral("/usr/bin/printf"), {QStringLiteral("too-long")}};
#endif
    request.maximumOutputBytes = 3;
    QVERIFY_EXCEPTION_THROWN(relay::ProcessRunner::run(request), relay::ProcessError);
  }

  void capturesOutput() {
#ifdef Q_OS_WIN
    const relay::ProcessRequest request{QStringLiteral("cmd.exe"), {QStringLiteral("/C"), QStringLiteral("echo relay")}};
#else
    const relay::ProcessRequest request{QStringLiteral("/usr/bin/printf"), {QStringLiteral("relay")}};
#endif
    const auto result = relay::ProcessRunner::run(request);
    QCOMPARE(QString::fromUtf8(result.standardOutput).trimmed(), QStringLiteral("relay"));
  }

  void idleLimitAllowsLongRunsThatKeepReporting() {
    // Two seconds of work in total, never silent for more than about 0.4 s.
#ifdef Q_OS_WIN
    relay::ProcessRequest request{QStringLiteral("powershell.exe"),
        {QStringLiteral("-NoProfile"), QStringLiteral("-Command"),
         QStringLiteral("1..5 | ForEach-Object { [Console]::Out.WriteLine($_); [Console]::Out.Flush(); Start-Sleep -Milliseconds 400 }")}};
    request.idleTimeoutMilliseconds = 3000;
#else
    relay::ProcessRequest request{QStringLiteral("/bin/sh"),
        {QStringLiteral("-c"), QStringLiteral("for i in 1 2 3 4 5; do echo $i; sleep 0.4; done")}};
    request.idleTimeoutMilliseconds = 1500;
#endif
    request.timeoutMilliseconds = 0;
    const auto result = relay::ProcessRunner::run(request);
    QCOMPARE(QString::fromUtf8(result.standardOutput).split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts).size(), 5);
  }

  void idleLimitStopsASilentProcess() {
#ifdef Q_OS_WIN
    relay::ProcessRequest request{QStringLiteral("powershell.exe"),
        {QStringLiteral("-NoProfile"), QStringLiteral("-Command"), QStringLiteral("Start-Sleep -Seconds 20")}};
    request.idleTimeoutMilliseconds = 3000;
#else
    relay::ProcessRequest request{QStringLiteral("/bin/sleep"), {QStringLiteral("20")}};
    request.idleTimeoutMilliseconds = 500;
#endif
    request.timeoutMilliseconds = 0;
    QElapsedTimer elapsed;
    elapsed.start();
    try {
      static_cast<void>(relay::ProcessRunner::run(request));
      QFAIL("A silent process outlived its idle limit.");
    } catch (const relay::ProcessError& error) {
      QVERIFY2(error.qMessage().contains(QStringLiteral("received nothing for")), qPrintable(error.qMessage()));
    }
    QVERIFY(elapsed.elapsed() < 15000);

    relay::AsyncProcess process;
    QSignalSpy failed(&process, &relay::AsyncProcess::failed);
    process.start(request);
    QTRY_COMPARE_WITH_TIMEOUT(failed.size(), 1, 15000);
    QVERIFY(failed.front().front().toString().contains(QStringLiteral("received nothing for")));
  }

  void cancelsAsynchronousProcesses() {
    relay::AsyncProcess process;
    QSignalSpy failed(&process, &relay::AsyncProcess::failed);
#ifdef Q_OS_WIN
    relay::ProcessRequest request{QStringLiteral("ping.exe"),
                                  {QStringLiteral("-n"), QStringLiteral("10"), QStringLiteral("127.0.0.1")}};
#else
    relay::ProcessRequest request{QStringLiteral("/bin/sleep"), {QStringLiteral("10")}};
#endif
    process.start(request);
    QTRY_VERIFY(process.isRunning());
    process.cancel();
    QTRY_COMPARE(failed.size(), 1);
    QCOMPARE(failed.front().front().toString(), QStringLiteral("Operation canceled."));
  }
};

QTEST_GUILESS_MAIN(ProcessRunnerTest)
#include "tst_process_runner.moc"
