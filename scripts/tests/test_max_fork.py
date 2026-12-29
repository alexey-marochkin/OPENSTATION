"""Проверки границ выпуска Max без сети и без изменения станции."""
import hashlib
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from scripts import package_max_fork as package


class MaxForkTest(unittest.TestCase):
    # Имитируем базовые подписанные компоненты и ELF с отдельным номером сборки.
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.tag = "v2.0.46-fork.1"
        self.binary = self.root / "openstationd"
        self.binary.write_bytes(b"\x7fELF\x02\x01" + bytes(10) + b"\x03\0\xb7\0/system/bin/linker64\0v2.0.46-fork.1\x002.0.46\0")
        self.base = dict(device="yandexstation_2", channel="max", version="2.0.46", files={"bootlogod": {}})
        pins = {}
        for key, (name, _) in package.APKS.items():
            data = key.encode()
            (self.root / name).write_bytes(data)
            digest = hashlib.sha256(data).hexdigest()
            pins[key] = (name, digest)
            self.base["files"][key] = dict(fileName=name, size=len(data), sha256=digest,
                url=f"https://github.com/Olegu621/OPENSTATION/releases/download/v2.0.46/{name}")
        self.enterContext(patch.object(package, "APKS", pins))

    # Генерируем манифест из текущего состояния временной базы.
    def generate(self):
        (self.root / "manifest.json").write_text(json.dumps(self.base), encoding="utf-8")
        return package.manifest(self.tag, "a" * 40, self.root, self.binary)

    # Не переносим даже присутствующие в базе необязательные компоненты загрузки.
    def test_only_daemon_changes(self):
        m = self.generate()
        self.assertEqual((m["version"], m["forkBuild"]), ("2.0.46", self.tag))
        self.assertEqual(set(m["files"]), {"daemon", "launcher", "ime"})
        for key in ("launcher", "ime"):
            self.assertEqual(m["files"][key], self.base["files"][key])
        daemon = m["files"]["daemon"]
        self.assertEqual(daemon["url"], f"https://github.com/alexey-marochkin/OPENSTATION/releases/download/{self.tag}/openstationd")
        self.assertEqual(daemon["sha256"], hashlib.sha256(self.binary.read_bytes()).hexdigest())

    # Описание на ТВ должно относиться к текущему выпуску, а не к первому релизу форка.
    def test_second_release(self):
        first = self.generate()
        self.tag = "v2.0.46-fork.2"
        self.binary.write_bytes(self.binary.read_bytes().replace(b"-fork.1", b"-fork.2"))
        second = self.generate()
        self.assertIn("Дом с Алисой", second["changelog"])
        self.assertIn("Ассистент", second["changelog"])
        self.assertEqual([k for k in first["files"] if first["files"][k] != second["files"][k]], ["daemon"])

    # Описание третьего выпуска должно отражать Silero VAD и подготовку ChatGPT Realtime.
    def test_third_release(self):
        second_tag = "v2.0.46-fork.2"
        self.tag = second_tag
        self.binary.write_bytes(self.binary.read_bytes().replace(b"-fork.1", b"-fork.2"))
        second = self.generate()
        self.tag = "v2.0.46-fork.3"
        self.binary.write_bytes(self.binary.read_bytes().replace(b"-fork.2", b"-fork.3"))
        third = self.generate()
        self.assertIn("Silero VAD", third["changelog"])
        self.assertIn("ChatGPT Realtime", third["changelog"])
        self.assertEqual([k for k in second["files"] if second["files"][k] != third["files"][k]], ["daemon"])

    # Модель и изменённый плеер не должны появиться в OTA вместе со службой.
    def test_fourth_release(self):
        self.tag = "v2.0.46-fork.4"
        self.binary.write_bytes(self.binary.read_bytes().replace(b"-fork.1", b"-fork.4"))
        fourth = self.generate()
        self.assertEqual(set(fourth["files"]), {"daemon", "launcher", "ime"})
        for key in package.APKS:
            self.assertEqual(fourth["files"][key], self.base["files"][key])
        for text in (self.tag, "только по имени", "отдельная модель WeSpeaker CAM++", "18+", "блокируется"):
            self.assertIn(text, fourth["changelog"])

    # Подмена APK вместе с соответствующим хешем в базе не должна пройти.
    def test_changed_apk(self):
        (self.root / "OpenStationIME.apk").write_bytes(b"bad")
        self.base["files"]["ime"]["sha256"] = hashlib.sha256(b"bad").hexdigest()
        self.assertRaises(ValueError, self.generate)

    # Нельзя направить станцию на другой источник при совпадении хеша.
    def test_changed_url(self):
        self.base["files"]["launcher"]["url"] = "https://github.com/other/test"
        self.assertRaises(ValueError, self.generate)

    # Не допускаем чужую модель, тег от другой сборки или неподходящий бинарник.
    def test_incompatible_builds(self):
        for tag in ("v2.0.46", "v2.0.46-fork.2", "v2.0.47-fork.1", "../fork.1"):
            self.tag = tag
            self.assertRaises(ValueError, self.generate)
        self.tag = "v2.0.46-fork.1"
        self.base["channel"] = "one"
        self.assertRaises(ValueError, self.generate)
        self.base["channel"] = "max"
        self.binary.write_bytes(b"not an executable")
        self.assertRaises(ValueError, self.generate)
