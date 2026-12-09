#include "relay/ssh_service.hpp"

#include <QTest>
#include <stdexcept>

class SshServiceTest final : public QObject {
  Q_OBJECT

 private slots:
  void transportUsesTheUserChosenInTheProfile() {
    relay::SshProfile profile;
    profile.host = QStringLiteral("example.test");
    profile.user = QStringLiteral("deploy");
    relay::SshService service;
    QVERIFY(service.commandFor(profile).contains(QStringLiteral("-l 'deploy'")));
  }

  void selectedIdentitySupportsGithubSshButNeverAnotherHost() {
    relay::SshProfile profile;
    profile.host = QStringLiteral("github.com");
    profile.user = QStringLiteral("git");
    profile.identityFile = QStringLiteral("/keys/work key");
    relay::SshService service;
    const auto command = service.commandFor(profile);
    QVERIFY(command.contains(QStringLiteral("-i '/keys/work key'")));
    QCOMPARE(service.commandForRemote(profile, QStringLiteral("git@github.com:a/b.git")), command);
    QCOMPARE(service.commandForRemote(profile, QStringLiteral("ssh://git@GITHUB.COM/a/b.git")), command);
    QVERIFY(service.commandForRemote(profile, QStringLiteral("https://github.com/a/b.git")).isEmpty());
    QVERIFY_THROWS_EXCEPTION(std::runtime_error, service.commandForRemote(profile, QStringLiteral("git@other.example:a/b.git")));
  }

  void parsesRemoteForms() {
    const auto explicitRemote = relay::SshService::parseRemote(QStringLiteral("ssh://git@example.com:2222/team/repo.git"));
    QVERIFY(explicitRemote);
    QCOMPARE(explicitRemote->host, QStringLiteral("example.com"));
    QCOMPARE(explicitRemote->port, std::optional<quint16>(2222));
    const auto scp = relay::SshService::parseRemote(QStringLiteral("git@example.com:team/repo.git"));
    QVERIFY(scp);
    QCOMPARE(scp->path, QStringLiteral("team/repo.git"));
    QVERIFY(!relay::SshService::parseRemote(QStringLiteral("C:\\work\\repo")));
  }

  void keepsGithubSeparate() {
    QVERIFY(relay::SshService::isGitHubRemote(QStringLiteral("https://github.com/a/b.git")));
    QVERIFY(relay::SshService::isGitHubRemote(QStringLiteral("git@github.com:a/b.git")));
    QVERIFY(!relay::SshService::isGitHubRemote(QStringLiteral("git@gitlab.com:a/b.git")));
  }

  void quotesShellValues() {
    QCOMPARE(relay::SshService::shellQuote(QStringLiteral("a'b")), QStringLiteral("'a'\\''b'"));
  }

  void describesFailuresWithoutKeyPaths() {
    const auto result = relay::SshService::describeResult(QStringLiteral("git.example"), 255,
                                                           QStringLiteral("Permission denied (publickey)."));
    QVERIFY(!result.ok);
    QVERIFY(result.message.contains(QStringLiteral("git.example")));
    QVERIFY(!result.message.contains(QStringLiteral("id_ed25519")));

    const auto changed = relay::SshService::describeResult(
        QStringLiteral("git.example"), 255,
        QStringLiteral("WARNING: REMOTE HOST IDENTIFICATION HAS CHANGED!"));
    QVERIFY(!changed.ok);
    QVERIFY(changed.message.contains(QStringLiteral("has changed")));
  }

  void rejectsOptionLikeHostsAndUsers() {
    relay::SshProfile badHost;
    badHost.host = QStringLiteral("-oProxyCommand=id");
    QVERIFY(!relay::SshService::normalizeProfile(badHost).has_value());

    relay::SshProfile badUser;
    badUser.host = QStringLiteral("git.example.com");
    badUser.user = QStringLiteral("-V");
    QVERIFY(!relay::SshService::normalizeProfile(badUser).has_value());

    relay::SshProfile whitespaceUser;
    whitespaceUser.host = QStringLiteral("git.example.com");
    whitespaceUser.user = QStringLiteral("git user");
    QVERIFY(!relay::SshService::normalizeProfile(whitespaceUser).has_value());
  }
};

QTEST_APPLESS_MAIN(SshServiceTest)
#include "tst_ssh_service.moc"
