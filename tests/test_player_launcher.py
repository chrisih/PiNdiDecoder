import importlib.util
import pathlib
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location(
    "launcher", pathlib.Path(__file__).resolve().parents[1] / "systemd/player-launch.py")
launcher = importlib.util.module_from_spec(spec)
spec.loader.exec_module(launcher)


class LauncherTests(unittest.TestCase):
    def test_profiles(self):
        for profile, flags, bandwidth in [
            ("performance", ["--performance"], "low"),
            ("quality", ["--hwdec", "--play"], "high"),
            ("software", ["--play"], "high"),
        ]:
            with self.subTest(profile=profile):
                self.assertEqual(launcher.command({"source": "PC (Screen 1)", "profile": profile}),
                                 ([launcher.PLAYER, *flags, "PC (Screen 1)"], bandwidth))

    def test_invalid_selection(self):
        for source, profile in [("", "performance"), (" ", "performance"),
                                ("x" * 513, "performance"), ("a\x00b", "performance"),
                                (None, "performance"), ("a", "unknown"), ("a", [])]:
            with self.subTest(source=source, profile=profile):
                with self.assertRaises(ValueError):
                    launcher.command({"source": source, "profile": profile})

    def test_exec_preserves_source_and_bandwidth(self):
        with patch.object(launcher.Path, "read_text", return_value='{"source":"PC; test","profile":"performance"}'), patch.object(launcher.os, "execve") as execute:
            launcher.main()
            executable, args, env = execute.call_args.args
            self.assertEqual(executable, launcher.PLAYER)
            self.assertEqual(args, [launcher.PLAYER, "--performance", "PC; test"])
            self.assertEqual(env["PINDI_BANDWIDTH"], "low")

    def test_bad_json_does_not_launch(self):
        with patch.object(launcher.Path, "read_text", return_value="{"), patch.object(launcher.os, "execve") as execute:
            self.assertEqual(launcher.main(), 78)
            execute.assert_not_called()


if __name__ == "__main__":
    unittest.main()
