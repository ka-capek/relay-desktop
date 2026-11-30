#include "relay/github_auth.hpp"

#include <QTest>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <atomic>
#include <memory>
#include <stdexcept>
#include <thread>

class GitHubAuthTest final : public QObject {
  Q_OBJECT

 private slots:
  void bundledCliIsResolvedWithoutAnExternalPackagingFlag() {
    QTemporaryDir root;
    const auto resources = root.filePath(QStringLiteral("resources"));
    QVERIFY(QDir().mkpath(resources + QStringLiteral("/gh")));
#ifdef Q_OS_WIN
    const auto executable = resources + QStringLiteral("/gh/gh.exe");
#else
    const auto executable = resources + QStringLiteral("/gh/gh");
#endif
    QFile file(executable);
    QVERIFY(file.open(QIODevice::WriteOnly)); file.write("fixture"); file.close();
    relay::GitHubAuth auth({root.path(), resources, root.filePath(QStringLiteral("data")), false});
    QCOMPARE(auth.executable(), executable);
  }

  void invalidAndExpiredAccountListsCannotBecomeLogout() {
    QVERIFY_EXCEPTION_THROWN(relay::GitHubAuth::accountsFromStatus(QByteArrayLiteral("not json")), std::runtime_error);
    QVERIFY_EXCEPTION_THROWN(relay::GitHubAuth::accountsFromStatus(QByteArrayLiteral("{}")), std::runtime_error);
    QVERIFY_EXCEPTION_THROWN(relay::GitHubAuth::accountsFromStatus(QByteArrayLiteral("{\"hosts\":{\"github.com\":[{\"login\":\"expired\",\"state\":\"failure\"}]}}")), std::runtime_error);
    QVERIFY(relay::GitHubAuth::accountsFromStatus(QByteArrayLiteral("{\"hosts\":{}}")).isEmpty());
  }

  void parsesSingleAndMultipleAccounts() {
    const auto single = relay::GitHubAuth::accountsFromStatus(R"({"hosts":{"github.com":{"login":"one","active":true}}})");
    QCOMPARE(single.size(), 1);
    QCOMPARE(single.front().handle, QStringLiteral("one"));
    QVERIFY(single.front().active);

    const auto multiple = relay::GitHubAuth::accountsFromStatus(R"({"hosts":{"github.com":[{"login":"one","active":false},{"login":"two","active":true}]}})");
    QCOMPARE(multiple.size(), 2);
    QCOMPARE(multiple.back().handle, QStringLiteral("two"));
  }

  void findsFragmentedLoginCode() {
    const auto progress = relay::GitHubAuth::loginProgressFromOutput(
        QStringLiteral("Copy code ABCD-1234"), QStringLiteral("1234"));
    QCOMPARE(progress.code, QStringLiteral("ABCD-1234"));
    QCOMPARE(progress.verificationUrl, QStringLiteral("https://github.com/login/device"));
  }

  void loginReportsTheDeviceCodeWhileGitHubCliWaits() {
#ifdef Q_OS_WIN
    QSKIP("Uses a POSIX shell script as a GitHub CLI fixture.");
#else
    QTemporaryDir root;
    const auto resources = root.filePath(QStringLiteral("resources"));
    QVERIFY(QDir().mkpath(resources + QStringLiteral("/gh")));
    QFile script(resources + QStringLiteral("/gh/gh"));
    QVERIFY(script.open(QIODevice::WriteOnly));
    // gh 2.98-2.100 without a terminal: the code goes to stderr, then gh polls
    // GitHub until the user enters it.
    script.write("#!/bin/sh\n"
                 "printf '\\n! One-time code (ABC1-2345) copied to clipboard\\n' >&2\n"
                 "printf 'Open this URL to continue in your web browser: https://github.com/login/device\\n' >&2\n"
                 "exec sleep 30\n");
    script.close();
    QVERIFY(script.setPermissions(script.permissions() | QFileDevice::ExeOwner));
    relay::GitHubAuth auth({root.path(), resources, root.filePath(QStringLiteral("data")), false});

    QString code;
    auto canceled = std::make_shared<std::atomic_bool>(false);
    std::thread watchdog([canceled] {
      for (int i = 0; i < 100 && !canceled->load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
      canceled->store(true);
    });
    try {
      auth.login([&code, canceled](const relay::GitHubLoginProgress& progress) {
        if (!progress.code.isEmpty()) {
          code = progress.code;
          canceled->store(true);
        }
      }, canceled);
    } catch (const std::runtime_error&) {
    }
    canceled->store(true);
    watchdog.join();
    QCOMPARE(code, QStringLiteral("ABC1-2345"));
#endif
  }

  void scrubsInheritedTokens() {
    qputenv("GH_TOKEN", QByteArrayLiteral("secret"));
    qputenv("GITHUB_TOKEN", QByteArrayLiteral("secret"));
    relay::GitHubAuth auth({QStringLiteral("/source"), QStringLiteral("/resources"), QStringLiteral("/data"), false});
    const auto environment = auth.environment();
    QVERIFY(!environment.contains(QStringLiteral("GH_TOKEN")));
    QVERIFY(!environment.contains(QStringLiteral("GITHUB_TOKEN")));
    QCOMPARE(environment.value(QStringLiteral("GH_CONFIG_DIR")), QStringLiteral("/data/github-cli"));
  }
};

QTEST_APPLESS_MAIN(GitHubAuthTest)
#include "tst_github_auth.moc"
