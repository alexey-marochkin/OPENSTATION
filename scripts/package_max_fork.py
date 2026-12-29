"""Манифест тестовой службы Max, без переподписи или публикации APK."""
import hashlib
import json
import re
import sys
from datetime import datetime, timezone
from pathlib import Path


REPO = "alexey-marochkin/OPENSTATION"
VERSION = "2.0.46"
CHANGES = {
    "v2.0.46-fork.1": "Запуск ChatGPT Realtime, экспериментальный GPT-Live по явному выбору, штатный экран подключения пульта на ТВ.",
    "v2.0.46-fork.2": ("«Дом с Алисой»: статус подключения, плитки устройств по комнатам и настройки доступа. "
                       "Ассистент получает статус настройки Яндекс Дома отдельно от Home Assistant и может проверить список устройств."),
    "v2.0.46-fork.3": ("Умное голосовое перебивание на базе Silero VAD с выбором чувствительности и сохранением начала фразы. "
                       "Опциональная предварительная подготовка резервной сессии ChatGPT Realtime для ускорения отклика."),
    "v2.0.46-fork.4": ("Поиск устройств в подключённых системах умного дома, память по темам (по выбору) и семейные профили. "
                       "Перебивание по умолчанию — только по имени. Для распознавания голоса и естественного диалога нужна отдельная модель WeSpeaker CAM++. "
                       "Детский режим: без поддержки фильтра 18+ в плеере голосовой запуск музыки для ребёнка блокируется."),
}
APKS = {
    "launcher": ("OpenStationLauncher.apk", "467a0e8d82772dcd719fd45eb71dd3d748353d880428588e34e01481b5fdc559"),
    "ime": ("OpenStationIME.apk", "c8657c8b739d1c5dac8a65a70906c38b5ce7a58481e9939e2a785fbdde9451eb"),
}


# Проверяем зафиксированные APK автора, даже если изменён сам исходный манифест.
def official_apks(base, firmware):
    files = {}
    for key, (name, expected) in APKS.items():
        data = (firmware / name).read_bytes()
        entry = dict(fileName=name, size=len(data), sha256=expected,
                     url=f"https://github.com/Olegu621/OPENSTATION/releases/download/v{VERSION}/{name}")
        if hashlib.sha256(data).hexdigest() != expected or base["files"][key] != entry:
            raise ValueError(f"Изменён официальный компонент {key}")
        files[key] = entry
    return files


# Оставляем версию Android-стека; идентификатор тестовой сборки хранится отдельно.
def manifest(tag, source, firmware, daemon):
    if not re.fullmatch(rf"v{re.escape(VERSION)}-fork\.[1-9][0-9]*", tag) or not re.fullmatch("[0-9a-f]{40}", source):
        raise ValueError("Неверный тег или коммит")
    base = json.loads((firmware / "manifest.json").read_text(encoding="utf-8-sig"))
    if (base["device"], base["channel"], base["version"]) != ("yandexstation_2", "max", VERSION):
        raise ValueError("Не та база Max")
    binary = daemon.read_bytes()
    if not (0 < len(binary) <= 64 * 1024**2 and binary.startswith(b"\x7fELF\x02\x01")
            and binary[16:20] == b"\x03\x00\xb7\x00" and b"/system/bin/linker64\0" in binary
            and tag.encode() + b"\0" in binary and VERSION.encode() + b"\0" in binary):
        raise ValueError("Ожидался Android arm64 PIE с нужным тегом и версией")
    files = official_apks(base, firmware)
    files["daemon"] = dict(fileName="openstationd", size=len(binary), sha256=hashlib.sha256(binary).hexdigest(),
                           url=f"https://github.com/{REPO}/releases/download/{tag}/openstationd")
    return dict(name="OpenStation Max", edition="OpenStation Max", device="yandexstation_2", channel="max",
                isBeta=True, autonomous=True, version=VERSION, forkBuild=tag, sourceCommit=source,
                buildTimeUtc=datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"), files=files,
                changelog=f"{tag}: тестовая служба Max. {CHANGES.get(tag, 'Обновление службы.')} Лаунчер и клавиатура без изменений.")


if __name__ == "__main__":
    tag, source, directory = sys.argv[1:]
    out = Path(directory)
    result = manifest(tag, source, Path("firmware"), out / "openstationd")
    (out / "manifest.json").write_bytes((json.dumps(result, indent=2, ensure_ascii=False) + "\n").encode())
