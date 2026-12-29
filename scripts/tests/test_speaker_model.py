"""Проверка подготовки весов без сети и без биометрических данных."""

import hashlib
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from scripts import prepare_speaker_model as model


class SpeakerModelTest(unittest.TestCase):
    def test_digest_and_existing_files(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "fixture"
            source.write_bytes(b"valid")
            out = Path(tmp) / "out"
            with patch.object(model, "SIZE", 5), patch.object(model, "SHA256", hashlib.sha256(b"valid").hexdigest()):
                result = model.prepare(out, source)
                self.assertEqual(model.prepare(out), result)
                result.write_bytes(b"other")
                self.assertRaises(ValueError, model.prepare, out, source)
                self.assertEqual(result.read_bytes(), b"other")

    def test_broken_download(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "fixture"
            source.write_bytes(b"broken")
            self.assertRaises(ValueError, model.prepare, Path(tmp), source)
            self.assertFalse((Path(tmp) / model.NAME).exists())
