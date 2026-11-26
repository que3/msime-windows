"""Check the production install order that protects user configuration."""

from pathlib import Path
import unittest


INSTALLER = Path(__file__).resolve().parents[1]
SCRIPT = (INSTALLER / "msime_setup.iss").read_text(encoding="utf-8")
MIGRATION = (INSTALLER / "config_migration.iss").read_text(encoding="utf-8")


def function_body(name: str, kind: str = "function") -> str:
    start = SCRIPT.index(f"{kind} {name}(")
    return SCRIPT[start : SCRIPT.index("\nend;", start)]


class ConfigMigrationTests(unittest.TestCase):
    def test_migration_conflict_is_checked_before_stop_and_migration(self):
        prepare = function_body("PrepareToInstall")
        migrate = function_body("MigrateUserDataDir")

        self.assertLess(prepare.index("ConfigMigrationProblem("), prepare.index("StopImeProcesses;"))
        self.assertLess(migrate.index("ConfigMigrationProblem("), migrate.index("Log('Migrating user data"))
        self.assertIn("ConfigMigrationFailure(", migrate)

    def test_conflict_is_rejected_on_the_data_dir_page(self):
        self.assertIn("ConfigMigrationProblem(", function_body("NextButtonClick"))

    def test_the_cloud_choice_page_is_gone(self):
        # 云候选和候选翻译已经移除：向导里没有联网功能页，安装器不往用户配置里写任何联网开关，
        # 也不因为翻译覆盖表搬不动而中止安装。
        self.assertFalse((INSTALLER / "cloud_choice.iss").exists())
        self.assertIn('#include "config_migration.iss"', SCRIPT)
        for text in (SCRIPT, MIGRATION):
            for removed in ("NetworkPage", "cloud_candidates", "ApplyNetworkChoiceToUserConfig",
                            "TranslationMigrationFailure", "CreateInputOptionPage"):
                self.assertNotIn(removed, text)
        self.assertNotIn("custom_translations", MIGRATION)
        self.assertNotIn("function ShouldSkipPage", SCRIPT)


if __name__ == "__main__":
    unittest.main()
