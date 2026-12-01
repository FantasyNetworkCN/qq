#!/usr/bin/env python3
"""Stage only the version-pinned native signing dependencies from a local deb."""

import argparse
import hashlib
import subprocess
import tarfile
import tempfile
from pathlib import Path


def import_bundle(deb: Path) -> None:
    vendor = Path(__file__).resolve().parents[1] / "vendor" / "qq-signing"
    metadata = subprocess.check_output(
        ["dpkg-deb", "-f", str(deb), "Package", "Version", "Architecture"], text=True
    )
    fields = dict(line.split(": ", 1) for line in metadata.splitlines())
    if fields != {"Package": "linuxqq", "Version": "3.2.36-55123", "Architecture": "amd64"}:
        raise ValueError("需要 QQ 3.2.36-55123 amd64 的 deb")

    files = {}
    for line in (vendor / "SHA256SUMS").read_text().splitlines():
        digest, name = line.split(maxsplit=1)
        files[name] = digest
    prefix = "opt/QQ/resources/app/"
    with tempfile.TemporaryDirectory(prefix=".import-", dir=vendor) as temp:
        staging = Path(temp)
        seen = set()
        with subprocess.Popen(["dpkg-deb", "--fsys-tarfile", str(deb)], stdout=subprocess.PIPE) as proc:
            with proc.stdout, tarfile.open(fileobj=proc.stdout, mode="r|") as archive:
                for item in archive:
                    path = item.name.removeprefix("./")
                    if not path.startswith(prefix):
                        continue
                    name = path[len(prefix):]
                    if name not in files:
                        continue
                    if not item.isfile() or name in seen:
                        raise ValueError(f"签名依赖不是唯一的常规文件: {name}")
                    target = staging / name
                    target.parent.mkdir(parents=True, exist_ok=True)
                    digest = hashlib.sha256()
                    with archive.extractfile(item) as source, target.open("wb") as output:
                        for chunk in iter(lambda: source.read(256 * 1024), b""):
                            digest.update(chunk)
                            output.write(chunk)
                    if digest.hexdigest() != files[name]:
                        raise ValueError(f"签名依赖 SHA-256 不匹配: {name}")
                    seen.add(name)
            if proc.wait() != 0:
                raise ValueError("读取 deb 失败")
        if missing := files.keys() - seen:
            raise ValueError("deb 缺少签名依赖: " + ", ".join(sorted(missing)))

        # Publish the module last so a first-time configure only sees a complete bundle.
        for name in [name for name in files if name != "wrapper.node"] + ["wrapper.node"]:
            target = vendor / name
            target.parent.mkdir(parents=True, exist_ok=True)
            (staging / name).replace(target)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("deb", type=Path)
    args = parser.parse_args()
    try:
        import_bundle(args.deb.resolve(strict=True))
    except (OSError, ValueError, subprocess.SubprocessError, tarfile.TarError) as error:
        parser.exit(1, f"导入失败: {error}\n")
    print("签名依赖已导入 vendor/qq-signing/；请重新加载 CMake。")
