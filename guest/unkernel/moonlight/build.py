"""Assemble the same Linux ARM64 guest payload on every Virland build host."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import io
import json
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile

here = Path(__file__).resolve().parent
manifest = here / "sources.json"
sources = json.loads(manifest.read_text())


def fetch(name):
    item = sources[name]
    if args.inputs:
        path = args.inputs / name  # Nix supplies fixed-output fetchurl results.
    else:
        path = cache / item["sha256"]
        if not path.exists():
            urls = [item["url"]]
            if "snapshot" in item:
                urls.append("https://snapshot.debian.org/file/" + item["snapshot"])
            with tempfile.NamedTemporaryFile(dir=cache, delete=False) as tmp:
                try:
                    for url in urls:
                        if subprocess.run(["curl", "-fsSL", "--retry", "2", "-o", tmp.name, url]).returncode == 0:
                            if sha256(Path(tmp.name).read_bytes()).hexdigest() == item["sha256"]:
                                Path(tmp.name).replace(path)
                                break
                    else:
                        raise ValueError("Could not fetch verified " + name)
                finally:
                    Path(tmp.name).unlink(missing_ok=True)
    if sha256(path.read_bytes()).hexdigest() != item["sha256"]:
        raise ValueError(f"Unexpected digest for {name} in {path}")
    return path


def deb(path):
    # Read the data member of the ar archive without installing dpkg on macOS.
    with path.open("rb") as src:
        if src.read(8) != b"!<arch>\n":
            raise ValueError(f"Invalid deb archive {path}")
        while header := src.read(60):
            size = int(header[48:58])
            if header.startswith(b"data.tar."):
                return tarfile.open(fileobj=io.BytesIO(src.read(size)))
            src.seek(size + size % 2, 1)
    raise ValueError(f"Missing data archive in {path}")


def install(archive, member, output, mode=0o644):
    # Copy selected regular files, following library symlinks within the tar.
    with archive.extractfile(member) as source, output.open("wb") as dest:
        shutil.copyfileobj(source, dest)
    output.chmod(mode)


def build(out):
    guest = out / "guest"
    static = out / "static"
    licenses = out / "licenses"
    libs = guest / "lib"
    for directory in [guest, static, licenses, libs]:
        directory.mkdir(mode=0o755)
    with ThreadPoolExecutor(max_workers=6) as pool:
        inputs = dict(zip(sources, pool.map(fetch, sources)))
    with deb(inputs["sunshine"]) as archive:
        install(archive, "./usr/bin/sunshine", guest / "sunshine", 0o755)
    with tarfile.open(inputs["moonlight"]) as archive:
        install(archive, "package/web-server", guest / "web-server", 0o755)
        for member in archive:
            if member.isfile() and Path(member.name).parent == Path("package/static"):
                install(archive, member, static / Path(member.name).name)
    # Same empty URL prefix as the bundled server, served from trusted host files.
    (static / "config.js").write_text('window.__CONFIG_JS__ = {"path_prefix":""}\n')
    for name, item in sources.items():
        if "libs" in item:
            with deb(inputs[name]) as archive:
                for library in item["libs"]:
                    install(archive, "./usr/lib/aarch64-linux-gnu/" + library, libs / Path(library).name)
                # Debian shares the GCC runtime copyright via gcc-14-base.
                if name not in {"libgcc-s1", "libatomic1", "libstdc++6", "libgomp1"}:
                    install(archive, f"./usr/share/doc/{name}/copyright", licenses / name)
        elif name.endswith(("-LICENSE", "-NOTICE")):
            shutil.copyfile(inputs[name], licenses / name)
    for file in [manifest, here / "SOURCES.md"]:
        shutil.copyfile(file, licenses / file.name)
    # The guest reads this subdirectory through a read-only 9p mount.
    guest.chmod(0o755)
    libs.chmod(0o755)
    (libs / "ld-linux-aarch64.so.1").chmod(0o755)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--inputs", type=Path)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    if args.inputs:
        args.out.mkdir()
        build(args.out)
    else:
        cache = here.parents[2] / "build" / "moonlight"
        cache.mkdir(parents=True, exist_ok=True)
        key = sha256(manifest.read_bytes() + Path(__file__).read_bytes() + (here / "SOURCES.md").read_bytes())
        bundle = cache / ("bundle-" + key.hexdigest())
        if not bundle.exists():
            with tempfile.TemporaryDirectory(dir=cache) as tmp:
                out = Path(tmp) / "payload"
                out.mkdir()
                build(out)
                if not bundle.exists():
                    out.rename(bundle)
        print(bundle)
