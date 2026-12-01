"""Tests for .github/scripts/nexus_changelog.py."""

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / ".github" / "scripts"))

from nexus_changelog import NEXUS_CHANGELOG_MAX, cap_changelog  # noqa: E402


class CapChangelogTest(unittest.TestCase):
    def test_keeps_text_at_the_limit(self):
        text = "a" * NEXUS_CHANGELOG_MAX
        self.assertEqual(cap_changelog(text), text)

    def test_cuts_long_text_and_links_the_notes(self):
        result = cap_changelog("a" * (NEXUS_CHANGELOG_MAX + 1), "https://example.test/r")
        self.assertEqual(len(result), NEXUS_CHANGELOG_MAX)
        self.assertTrue(result.endswith("Full release notes: https://example.test/r"))


if __name__ == "__main__":
    unittest.main()
