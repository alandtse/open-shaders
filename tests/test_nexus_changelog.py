"""Tests for .github/scripts/nexus_changelog.py."""

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / ".github" / "scripts"))

from nexus_changelog import (  # noqa: E402
    NEXUS_CHANGELOG_MAX,
    append_release_notes,
    cap_changelog,
)


class CapChangelogTest(unittest.TestCase):
    def test_keeps_text_at_the_limit(self):
        text = "a" * NEXUS_CHANGELOG_MAX
        self.assertEqual(cap_changelog(text), text)

    def test_cuts_long_text_and_links_the_notes(self):
        result = cap_changelog("a" * (NEXUS_CHANGELOG_MAX + 1), "https://example.test/r")
        self.assertEqual(len(result), NEXUS_CHANGELOG_MAX)
        self.assertTrue(result.endswith("Full release notes: https://example.test/r"))


class AppendReleaseNotesTest(unittest.TestCase):
    def test_keeps_the_preamble_above_the_stripped_body(self):
        body = "Notes\r\n\r\n---\r\n\r\n# Feature Version Audit\r\ninternal"
        self.assertEqual(append_release_notes("Versions", body), "Versions\n\nNotes")

    def test_omits_the_separator_when_either_part_is_empty(self):
        self.assertEqual(append_release_notes("", "Notes"), "Notes")
        self.assertEqual(append_release_notes("Versions", ""), "Versions")

    def test_caps_the_combined_text(self):
        result = append_release_notes("Versions", "a" * NEXUS_CHANGELOG_MAX)
        self.assertEqual(len(result), NEXUS_CHANGELOG_MAX)
        self.assertTrue(result.startswith("Versions"))


if __name__ == "__main__":
    unittest.main()
