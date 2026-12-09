#include "relay/domain.hpp"

#include <QTest>

class DomainTest final : public QObject {
  Q_OBJECT

 private slots:
  void roundTripsThemeAndDefaultsLegacyState() {
    relay::AppState state;
    state.preferences.themeId = QStringLiteral("catppuccin-mocha");
    state.preferences.customTheme = {{QStringLiteral("accent"), QStringLiteral("#ff99cc")}};
    const auto loaded = relay::appStateFromJson(relay::mergeAppStateIntoJson(state, {}));
    QCOMPARE(loaded.preferences.themeId, state.preferences.themeId);
    QCOMPARE(loaded.preferences.customTheme, state.preferences.customTheme);
    QCOMPARE(relay::appStateFromJson({}).preferences.themeId, QStringLiteral("light"));
    state.preferences.editorId = QStringLiteral("custom");
    state.preferences.editorPath = QStringLiteral("/Applications/Editor.app");
    const auto editor = relay::appStateFromJson(relay::mergeAppStateIntoJson(state, {}));
    QCOMPARE(editor.preferences.editorId, QStringLiteral("custom"));
    QCOMPARE(editor.preferences.editorPath, QStringLiteral("/Applications/Editor.app"));
    QVERIFY(relay::appStateFromJson({}).preferences.editorId.isEmpty());
  }

  void mapsGitStatuses() {
    QCOMPARE(relay::fileStatusFromGit(QStringLiteral("??")), relay::FileStatus::added);
    QCOMPARE(relay::fileStatusFromGit(QStringLiteral(" D")), relay::FileStatus::deleted);
    QCOMPARE(relay::fileStatusFromGit(QStringLiteral(" M")), relay::FileStatus::modified);
  }

  void normalizesOrderingNames() {
    QCOMPARE(relay::repositoryOrderModeFromName(QStringLiteral("latest")), relay::RepositoryOrderMode::latest);
    QCOMPARE(relay::repositoryOrderModeFromName(QStringLiteral("invalid")), relay::RepositoryOrderMode::manual);
    QCOMPARE(relay::sortDirectionFromName(QStringLiteral("desc")), relay::SortDirection::descending);
  }

  void roundTripsCompatibleState() {
    relay::AppState state;
    relay::Account account;
    account.id = QStringLiteral("github-octo");
    account.githubIdText = QStringLiteral("octo");
    account.handle = QStringLiteral("octo");
    account.name = QStringLiteral("Octo Cat");
    state.accounts.append(account);
    state.activeAccountId = account.id;
    relay::RepositorySummary repository;
    repository.path = QStringLiteral("/tmp/repo");
    repository.name = QStringLiteral("repo");
    state.repositories.append(repository);
    state.manualOrder.append(repository.path);
    const auto json = relay::mergeAppStateIntoJson(state, {{QStringLiteral("futureField"), 7}});
    QCOMPARE(json.value(QStringLiteral("selectedRepositoryPath")), QJsonValue::Null);
    QCOMPARE(json.value(QStringLiteral("futureField")).toInt(), 7);
    const auto restored = relay::appStateFromJson(json);
    QCOMPARE(restored.accounts.front().githubIdText, QStringLiteral("octo"));
    QCOMPARE(restored.repositories.front().path, QStringLiteral("/tmp/repo"));
  }

  void preservesFalseFirstCommitSentinelAndSkipsMalformedEntries() {
    QJsonObject repo;
    repo.insert(QStringLiteral("path"), QStringLiteral("/tmp/empty"));
    repo.insert(QStringLiteral("name"), QStringLiteral("empty"));
    repo.insert(QStringLiteral("firstCommit"), false);
    const auto summary = relay::repositorySummaryFromJson(repo);
    QVERIFY(!summary.firstCommit.has_value());
    QVERIFY(summary.firstCommitChecked);
    QCOMPARE(relay::repositorySummaryToJson(summary).value(QStringLiteral("firstCommit")), QJsonValue(false));

    QJsonObject store;
    store.insert(QStringLiteral("accounts"), QJsonArray{QStringLiteral("not-an-object"), 42});
    store.insert(QStringLiteral("repositories"), QJsonArray{QJsonValue::Null, repo});
    const auto parsed = relay::appStateFromJson(store);
    QVERIFY(parsed.accounts.isEmpty());
    QCOMPARE(parsed.repositories.size(), 1);
    QCOMPARE(parsed.repositories.first().path, QStringLiteral("/tmp/empty"));
  }
};

QTEST_APPLESS_MAIN(DomainTest)
#include "tst_domain.moc"
