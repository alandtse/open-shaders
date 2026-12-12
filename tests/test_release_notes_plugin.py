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


if __name__ == "__main__":
    unittest.main()
