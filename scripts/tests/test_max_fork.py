"""Проверки границ выпуска Max без сети и без изменения станции."""
import hashlib
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from scripts import package_max_fork as package
from scripts import publish_max_fork as publish


class MaxOtaTest(unittest.TestCase):
    # OTA 2.0.46 сравнивает SHA-256, а не изменившийся URL клавиатуры.
    def test_pinned_apk_transition(self):
        previous = {"launcher": "467a0e8d82772dcd719fd45eb71dd3d748353d880428588e34e01481b5fdc559",
                    "ime": "c8657c8b739d1c5dac8a65a70906c38b5ce7a58481e9939e2a785fbdde9451eb"}
        changed = [key for key, (_, digest) in package.APKS.items() if previous[key] != digest]
        self.assertEqual(changed, ["launcher"])
        self.assertEqual(package.APKS["launcher"][1], "e322550960c69673fee80a4ce535243aa25e6b3a3f0137ec62272dd4ff771fbc")


class MaxForkTest(unittest.TestCase):
    # Имитируем базовые подписанные компоненты и ELF с отдельным номером сборки.
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.tag = "v2.0.49-fork.1"
        self.binary = self.root / "openstationd"
        self.binary.write_bytes(b"\x7fELF\x02\x01" + bytes(10) + b"\x03\0\xb7\0/system/bin/linker64\0v2.0.49-fork.1\x002.0.49\0")
        self.base = dict(device="yandexstation_2", channel="max", version="2.0.49", files={"bootlogod": {}})
        pins = {}
        for key, (name, _) in package.APKS.items():
            data = key.encode()
            (self.root / name).write_bytes(data)
            digest = hashlib.sha256(data).hexdigest()
            pins[key] = (name, digest)
            self.base["files"][key] = dict(fileName=name, size=len(data), sha256=digest,
                url=f"https://github.com/Olegu621/OPENSTATION/releases/download/v2.0.49/{name}")
        self.enterContext(patch.object(package, "APKS", pins))

    # Генерируем манифест из текущего состояния временной базы.
    def generate(self):
        (self.root / "manifest.json").write_text(json.dumps(self.base), encoding="utf-8")
        return package.manifest(self.tag, "a" * 40, self.root, self.binary)

    # Не переносим даже присутствующие в базе необязательные компоненты загрузки.
    def test_official_apks_and_fork_daemon(self):
        m = self.generate()
        self.assertEqual((m["version"], m["forkBuild"]), ("2.0.49", self.tag))
        self.assertEqual((m["device"], m["channel"], m.get("releaseTrack", "stable")), ("yandexstation_2", "max", "stable"))
        self.assertTrue(m["isBeta"])
        self.assertEqual(m["sourceCommit"], "a" * 40)
        self.assertEqual(set(m["files"]), {"daemon", "launcher", "ime"})
        for key in ("launcher", "ime"):
            self.assertEqual(m["files"][key], self.base["files"][key])
        daemon = m["files"]["daemon"]
        self.assertEqual(daemon["url"], f"https://github.com/alexey-marochkin/OPENSTATION/releases/download/{self.tag}/openstationd")
        self.assertEqual(daemon["sha256"], hashlib.sha256(self.binary.read_bytes()).hexdigest())
        for text in (self.tag, "лаунчер", "клавиатура", "Wi-Fi Intel 7265", "18+", "WeSpeaker CAM++"):
            self.assertIn(text, m["changelog"])

    # Описание на ТВ должно относиться к текущему выпуску, а не к первому релизу форка.
    def test_second_release(self):
        first = self.generate()
        self.tag = "v2.0.49-fork.2"
        self.binary.write_bytes(self.binary.read_bytes().replace(b"-fork.1", b"-fork.2"))
        second = self.generate()
        self.assertIn(self.tag, second["changelog"])
        self.assertNotIn(first["forkBuild"], second["changelog"])
        self.assertEqual([k for k in first["files"] if first["files"][k] != second["files"][k]], ["daemon"])

    # При смене базы номер начинается заново; внутри базы сравниваем числа, а не строки.
    def test_channel_upgrade(self):
        candidate = self.generate()
        previous = dict(candidate, version="2.0.46", forkBuild="v2.0.46-fork.4")
        publish.check_upgrade(previous, candidate)
        publish.check_upgrade(dict(candidate, forkBuild="v2.0.49-fork.9"),
                              dict(candidate, forkBuild="v2.0.49-fork.10"))

    # Не принимаем чужой канал, несовпадение базы и тега, повторную или устаревшую сборку.
    def test_reject_invalid_channel_or_rollback(self):
        candidate = self.generate()
        old = dict(candidate, version="2.0.46", forkBuild="v2.0.46-fork.4")
        for previous in (None, {}, dict(old, channel="one"), dict(old, device="other"),
                         dict(old, releaseTrack="beta"), dict(old, version="2.0.49"),
                         dict(old, forkBuild="v2.0.46-fork.0"), dict(old, forkBuild="v2.0.46-fork.04"),
                         dict(old, forkBuild="other"), dict(old, version="2.0.50", forkBuild="v2.0.50-fork.1"),
                         candidate, dict(candidate, forkBuild="v2.0.49-fork.10")):
            with self.subTest(previous=previous), self.assertRaises(ValueError):
                publish.check_upgrade(previous, candidate)
        for stamp in ("2020-01-01T00:00:00Z", "2030-1-01T00:00:00Z", None):
            later = dict(candidate, forkBuild="v2.0.49-fork.2", buildTimeUtc=stamp)
            self.assertRaises(ValueError, publish.check_upgrade, candidate, later)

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
        for tag in ("v2.0.49", "v2.0.49-fork.2", "v2.0.46-fork.1", "v2.0.49-fork.0", "../fork.1"):
            self.tag = tag
            self.assertRaises(ValueError, self.generate)
        self.tag = "v2.0.49-fork.1"
        self.base["version"] = "2.0.46"
        self.assertRaises(ValueError, self.generate)
        self.base["version"] = "2.0.49"
        self.base["channel"] = "one"
        self.assertRaises(ValueError, self.generate)
        self.base["channel"] = "max"
        self.base["releaseTrack"] = "beta"
        self.assertRaises(ValueError, self.generate)
        self.base["releaseTrack"] = "stable"
        self.binary.write_bytes(b"not an executable")
        self.assertRaises(ValueError, self.generate)
