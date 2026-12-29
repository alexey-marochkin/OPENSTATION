"""Подготовка проверенной модели диктора на ПК, без ADB и изменения настроек станции."""

import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


NAME = "wespeaker_en_voxceleb_CAM++.onnx"
REPO = "k2-fsa/sherpa-onnx"
TAG = "speaker-recongition-models"  # Такое написание используется в исходном релизе.
SHA256 = "00eddc01af58afef93d870df1138e41711619b4b7c1c505b48106ee003daa833"
SIZE = 29_281_675


def verify(path: Path) -> None:
    """Проверяет размер и SHA-256 конкретной версии модели из исходного релиза."""
    if path.stat().st_size != SIZE:
        raise ValueError("Не совпадает размер модели WeSpeaker CAM++")
    with path.open("rb") as src:
        digest = hashlib.file_digest(src, "sha256").hexdigest()
    if digest != SHA256:
        raise ValueError("Контрольная сумма модели не совпала")


def prepare(directory: Path, source: Path | None = None) -> Path:
    """Использует локальный файл либо GitHub CLI. Существующую модель никогда не заменяет."""
    directory.mkdir(parents=True, exist_ok=True)
    target = directory / NAME
    if target.exists():
        verify(target)
        return target
    with tempfile.TemporaryDirectory(dir=directory) as tmp:
        candidate = Path(tmp) / NAME
        if source is not None:
            shutil.copyfile(source, candidate)
        else:
            gh = shutil.which("gh")
            if not gh and os.name == "nt" and os.getenv("LOCALAPPDATA"):
                gh = str(Path(os.environ["LOCALAPPDATA"]) / "Programs/GitHub CLI/bin/gh.exe")
            if not gh:
                raise FileNotFoundError("Установите GitHub CLI или передайте файл через --source")
            subprocess.run([gh, "release", "download", TAG, "-R", REPO, "-p", NAME, "-D", tmp], check=True)
        verify(candidate)
        target.hardlink_to(candidate)
    return target


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, help="Каталог результата вне рабочей копии Git")
    parser.add_argument("--source", type=Path, help="Уже скачанная модель для офлайн-проверки")
    args = parser.parse_args()
    print(prepare(args.directory, args.source), SHA256)
