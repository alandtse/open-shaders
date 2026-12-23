import json
import shutil
import subprocess
import tempfile
import unittest

from test_release_plan import ROOT, TempRepo

PLUGIN = ROOT / "tools" / "release-first-parent-plugin.js"

GENERATE_NOTES = """
const [plugin, cwd, from] = process.argv.slice(1);
require(plugin)
  .generateNotes({}, {
    cwd,
    commits: [],
    logger: { log() {} },
    options: {},
    lastRelease: { gitHead: from },
    nextRelease: { version: '1.0.0' },
  })
  .then((notes) => process.stdout.write(JSON.stringify(notes)));
"""

PREPARE_MANUAL_RELEASE = """
const [config, cwd, repositoryUrl] = process.argv.slice(1);
process.env.MANUAL_RELEASE = 'true';
const { prepare } = require(config).plugins.find(plugin => plugin.prepare);
const context = {
  cwd, env: process.env, options: { repositoryUrl }, branch: { name: 'main' },
  nextRelease: { version: '1.0.0', gitTag: 'v1.0.0' },
};
prepare({}, context);
prepare({}, context);
"""

SQUASH_MESSAGE = """feat(api): add a service (#1)

BREAKING CHANGE: consumers must rebuild.

They should fall back when unavailable:
* to weather

* fix(api): keep wind out

BREAKING CHANGE: slot 22 changed.

Co-Authored-By: Someone <someone@example.com>

---------

Co-authored-by: Someone <someone@example.com>
"""


@unittest.skipUnless(shutil.which("node"), "node is not installed")
class BreakingNoteTests(unittest.TestCase):
    def test_note_stops_before_squashed_commits_and_trailers(self):
        with tempfile.TemporaryDirectory() as directory:
            repo = TempRepo(directory)
            repo.git("commit", "-q", "--allow-empty", "-m", "chore: base")
            base = repo.git("rev-parse", "HEAD")
            repo.git("commit", "-q", "--allow-empty", "-m", SQUASH_MESSAGE)
            result = subprocess.run(
                ["node", "-e", GENERATE_NOTES, str(PLUGIN), directory, base],
                capture_output=True,
                encoding="utf-8",
                check=True,
            )

        breaking = json.loads(result.stdout).split("### Features")[0]
        self.assertIn(
            "* consumers must rebuild.\n\nThey should fall back when unavailable:\n* to weather\n\n"
            "* slot 22 changed.\n\n",
            breaking,
        )
        self.assertNotIn("keep wind out", breaking)
        self.assertNotIn("Co-", breaking)


@unittest.skipUnless(shutil.which("node"), "node is not installed")
class ManualReleaseTests(unittest.TestCase):
    def test_promotion_with_unchanged_files_marks_only_the_stable_tag_once(self):
        with tempfile.TemporaryDirectory() as directory, tempfile.TemporaryDirectory() as remote:
            repo = TempRepo(directory)
            repo.git("init", "--bare", "-q", remote)
            repo.git("commit", "-q", "--allow-empty", "-m", "chore(release): 1.0.0-rc.1 [skip ci]")
            rc = repo.git("rev-parse", "HEAD")
            subprocess.run(
                ["node", "-e", PREPARE_MANUAL_RELEASE, str(ROOT / ".releaserc.js"), directory, remote],
                check=True,
            )
            self.assertEqual(repo.git("rev-parse", "HEAD^"), rc)
            self.assertEqual(repo.git("diff", rc, "HEAD"), "")
            self.assertEqual(repo.git("log", "-1", "--format=%(trailers:key=Manual-Release,valueonly)"), "v1.0.0")
            self.assertEqual(repo.git("--git-dir", remote, "rev-parse", "refs/heads/main"), repo.git("rev-parse", "HEAD"))

    def test_failed_push_reports_git_output_without_credentials(self):
        with tempfile.TemporaryDirectory() as directory:
            repo = TempRepo(directory)
            repo.git("commit", "-q", "--allow-empty", "-m", "chore: seed")
            result = subprocess.run(
                [
                    "node",
                    "-e",
                    PREPARE_MANUAL_RELEASE,
                    str(ROOT / ".releaserc.js"),
                    directory,
                    "https://x-access-token:secret@127.0.0.1:1/repo.git",
                ],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("Failed to push the manual release commit: fatal:", result.stderr)
            self.assertNotIn("secret", result.stderr)


if __name__ == "__main__":
    unittest.main()
