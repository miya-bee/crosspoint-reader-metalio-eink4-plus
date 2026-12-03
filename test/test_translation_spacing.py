"""Preserve the English string boundaries used by assembled UI labels."""
from pathlib import Path
import re
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from gen_i18n import generate_keys_header, parse_yaml_file


class TranslationSpacingTest(unittest.TestCase):
    def test_removed_languages_keep_legacy_slots_and_fall_back_to_english(self):
        for codes, expected_french in ((["EN", "JA"], "EN"), (["EN", "FR", "JA"], "FR")):
            with self.subTest(codes=codes), tempfile.TemporaryDirectory() as directory:
                header = Path(directory) / "I18nKeys.h"
                generate_keys_header(codes, codes, [code.lower() for code in codes], [], str(header))
                table = header.read_text(encoding="utf-8").split("V1_LANGUAGES[] = {")[1].split("};")[0]
                legacy_codes = re.findall(r"Language::(\w+)", table)
                self.assertEqual(len(legacy_codes), 22)
                self.assertEqual(legacy_codes[2], expected_french)
                self.assertEqual(set(legacy_codes), {"EN", expected_french})

    def test_localized_string_boundaries_match_english(self):
        directory = ROOT / "lib/I18n/translations"
        english = parse_yaml_file(str(directory / "english.yaml"))
        japanese = parse_yaml_file(str(directory / "japanese.yaml"))
        self.assertEqual({k for k in english if k.startswith("STR_")}, {k for k in japanese if k.startswith("STR_")})
        for key, source in english.items():
            if not key.startswith("STR_"):
                continue
            with self.subTest(key=key):
                target = japanese[key]
                self.assertEqual(len(source) - len(source.lstrip()), len(target) - len(target.lstrip()))
                self.assertEqual(len(source) - len(source.rstrip()), len(target) - len(target.rstrip()))


if __name__ == "__main__":
    unittest.main()
