"""Выпуск проверенного кандидата. Без --publish не пишет в GitHub."""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import tempfile
from datetime import datetime
from pathlib import Path

from package_max_fork import APKS, REPO, manifest


# Запускаем Git и GitHub CLI без оболочки; отказы не считаем отсутствием ветки.
def run(*args, data=None):
    return subprocess.run(args, input=data, stdout=subprocess.PIPE, check=True).stdout.decode().strip()


# Создаём отдельное дерево только с манифестом, не используя рабочий индекс и файлы разработчика.
def channel_commit(tag, content, parent):
    blob = run("git", "hash-object", "-w", "--stdin", data=content)
    firmware = run("git", "mktree", data=f"100644 blob {blob}\tmanifest.json\n".encode())
    root = run("git", "mktree", data=f"040000 tree {firmware}\tfirmware\n".encode())
    parents = ["-p", parent] if parent else []
    return run("git", "commit-tree", root, *parents, "-m", f"OpenStation Max OTA {tag}")


# Сверяем кандидат с исходниками тега, а не с локальной версией firmware/ из sparse-checkout.
def verify(tag, source, dist, tmp):
    for name in ["manifest.json", *(apk[0] for apk in APKS.values())]:
        with (tmp / name).open("xb") as output:
            subprocess.run(["git", "cat-file", "blob", f"{source}:firmware/{name}"], stdout=output, check=True)
    expected = manifest(tag, source, tmp, dist / "openstationd")
    data = (dist / "manifest.json").read_bytes()
    stamp = json.loads(data)["buildTimeUtc"]
    datetime.strptime(stamp, "%Y-%m-%dT%H:%M:%SZ")
    expected["buildTimeUtc"] = stamp
    if data != (json.dumps(expected, indent=2, ensure_ascii=False) + "\n").encode():
        raise SystemExit("Манифест не соответствует кандидату")
    return expected, data


# Только после обратного скачивания обоих файлов продвигаем канал обычным fast-forward push.
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("directory", type=Path)
    parser.add_argument("--publish", action="store_true")
    args = parser.parse_args()
    tag, dist = args.tag, args.directory
    if not re.fullmatch(r"v2\.0\.46-fork\.[1-9][0-9]*", tag):
        parser.error("Неверный тег Max")
    gh = shutil.which("gh") or str(Path(os.environ["LOCALAPPDATA"]) / "Programs/GitHub CLI/bin/gh.exe")
    if run(gh, "api", "--hostname", "github.com", "user", "--jq", ".login") != REPO.split("/")[0]:
        raise SystemExit("Проверьте аккаунт GitHub")
    for options in ([], ["--push"]):
        if run("git", "remote", "get-url", *options, "--all", "origin") != f"git@github.com:{REPO}.git":
            raise SystemExit("Проверьте origin")
    source = run("git", "rev-parse", "HEAD")
    if run("git", "status", "--porcelain", "--untracked-files=no"):
        raise SystemExit("Сначала проверьте незакоммиченные правки")
    refs = run("git", "ls-remote", "origin", "refs/heads/develop", "refs/heads/ota-max", f"refs/tags/{tag}")
    heads = {ref: sha for sha, ref in (line.split() for line in refs.splitlines())}
    if any(heads.get(ref) != source for ref in ("refs/heads/develop", f"refs/tags/{tag}")):
        raise SystemExit("Нужны совпадающие HEAD, origin/develop и лёгкий тег кандидата")
    parent = heads.get("refs/heads/ota-max")
    if parent:
        run("git", "fetch", "--no-tags", "origin", "refs/heads/ota-max")
        previous = json.loads(run("git", "cat-file", "blob", f"{parent}:firmware/manifest.json"))["forkBuild"]
        if not re.fullmatch(r"v2\.0\.46-fork\.[1-9][0-9]*", previous) or int(previous.split(".")[-1]) >= int(tag.split(".")[-1]):
            raise SystemExit("Номер сборки не растёт или изменилась база канала")
    with tempfile.TemporaryDirectory() as work:
        tmp = Path(work)
        candidate, content = verify(tag, source, dist, tmp)
        digest = candidate["files"]["daemon"]["sha256"]
        print(REPO, tag, source, digest, flush=True)
        if not args.publish:
            return
        notes = (candidate["changelog"] + "\n\nТолько для Max с официальной 2.0.46. Не полный комплект прошивки. "
                 "Устанавливать без force, только при изменении daemon. Озвучка обновления отключена. "
                 "Новый трёхэтапный мастер в APK не входит. Возврат: Olegu621/OPENSTATION, main, обычная проверка OTA."
                 f"\n\nИсходники: {source}\n\nSHA-256 openstationd: `{digest}`")
        names = ["openstationd", "manifest.json"]
        print(run(gh, "release", "create", tag, "-R", REPO, "--verify-tag", "--prerelease", "--latest=false",
                  "--title", f"OpenStation Max {tag}", "--notes", notes, *(dist / n for n in names)), flush=True)
        run(gh, "release", "download", tag, "-R", REPO, "--dir", tmp / "release", "-p", names[0], "-p", names[1])
        downloaded = hashlib.sha256((tmp / "release/openstationd").read_bytes()).hexdigest()
        if (tmp / "release/manifest.json").read_bytes() != content or downloaded != digest:
            raise SystemExit("Скачанные файлы отличаются; ветка OTA не изменена")
        commit = channel_commit(tag, content, parent)
        run("git", "push", "origin", f"{commit}:refs/heads/ota-max")
        print(f"ota-max: {commit}")


if __name__ == "__main__":
    main()
