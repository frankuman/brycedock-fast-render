"""Render a GUI-saved Bryce 3 scene with a private pool of warm workers."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import fcntl
import json
from pathlib import Path
import shutil
import socket
import subprocess
from tempfile import TemporaryDirectory
import time
import uuid

from PIL import Image, ImageChops

ROOT = Path(__file__).resolve().parent
STATE = ROOT / ".state"
WORK = STATE / "workspace"
CONTAINER = "brycedock-fast-render"
VOLUME = "brycedock-fast-render-data"
HASH = "7cceb0d75130a70a9783e43aab089bdb27bf9e060f9ea7f0a2ba02b7e399ebe7"
PORT = 19300
STRIPE = 16


def docker(*args, optional=False):
    result = subprocess.run(["docker", *args], capture_output=True, text=True)
    if result.returncode and not optional:
        raise RuntimeError(result.stderr.strip() or f"docker {args[0]} failed")
    return result.stdout.strip()


def inspect(name):
    data = docker("container", "inspect", name, optional=True)
    records = json.loads(data) if data else []
    return records[0] if records else None


def verify(container):
    result = docker("exec", container, "sha256sum", "/data/bryce3d/Bryce 3D.exe")
    if result.split()[0] != HASH:
        raise RuntimeError("The installed Bryce executable does not match the renderer hook")


def setup(main):
    master = inspect(main)
    if not master or not master["State"]["Running"]:
        raise RuntimeError(f"Start {main} and finish Bryce setup before using the add-on")
    image = master["Image"]
    if docker("image", "inspect", "-f", "{{.Architecture}}", image) != "amd64":
        raise RuntimeError("This prototype has an x86-64 Docker image requirement")
    if not any(mount["Destination"] == "/data" for mount in master["Mounts"]):
        raise RuntimeError("The upstream container has no /data mount")
    verify(main)
    binaries = WORK / "brycerender"
    binaries.mkdir(parents=True, exist_ok=True)
    for name in ("brycehook.dll", "brycerender.exe"):
        source = ROOT / "native" / name
        if not source.is_file():
            raise RuntimeError("Build the renderer first with ./build.sh")
        target = binaries / name
        if not target.is_file() or source.read_bytes() != target.read_bytes():
            shutil.copyfile(source, target)

    worker = inspect(CONTAINER)
    if worker:
        if not any(m["Destination"] == "/workspace" and m["Source"] == str(WORK) for m in worker["Mounts"]):
            raise RuntimeError(f"{CONTAINER} belongs to a different add-on directory")
        if not worker["State"]["Running"]:
            docker("start", CONTAINER)
    else:
        docker("volume", "create", VOLUME)
        docker("run", "--rm", "--user", "0", "--entrypoint", "bash",
               "--volumes-from", f"{main}:ro", "-v", f"{VOLUME}:/clone", image, "-c",
               'test -f "/clone/bryce3d/Bryce 3D.exe" || cp -a /data/. /clone/')
        docker("run", "-d", "--name", CONTAINER,
               "-v", f"{WORK}:/workspace", "-v", f"{VOLUME}:/data",
               "-p", f"127.0.0.1:{PORT+1}-{PORT+16}:9201-9216", "--shm-size", "512m", image)
    verify(CONTAINER)
    mapped = docker("port", CONTAINER, "9201/tcp")
    if mapped != f"127.0.0.1:{PORT+1}":
        raise RuntimeError(f"{CONTAINER} uses {mapped}. Set --port-base to match the existing pool.")
    deadline = time.monotonic() + 60
    while not docker("exec", "-u", "bryce", "-e", "DISPLAY=:0", CONTAINER,
                     "xdotool", "getdisplaygeometry", optional=True):
        if time.monotonic() >= deadline:
            raise RuntimeError("The background container's display did not start")
        time.sleep(0.5)


def request(worker, message, timeout=600):
    with socket.create_connection(("127.0.0.1", PORT+worker), timeout=timeout) as sock:
        sock.sendall((message+"\n").encode())
        with sock.makefile("r", encoding="utf-8", errors="replace") as stream:
            return stream.readline().strip()


def ready(worker):
    try:
        return request(worker, "PING", timeout=1).startswith("PONG")
    except OSError:
        return False


def start_workers(count):
    for worker in range(1, count+1):
        if ready(worker):
            continue
        shell = rf"""
set -e
prefix=/data/wine-fast-{worker}
if [ ! -f "$prefix/.bryce_initialized" ]; then
    cp -a /data/wine "$prefix"
fi
export WINEPREFIX="$prefix"
cd /workspace
setsid wine 'E:\brycerender\brycerender.exe' - - 1x1 --serve {9200+worker} > /tmp/fast-render-{worker}.log 2>&1
"""
        # Raw Windows separators must reach Wine intact.
        docker("exec", "-d", "-u", "bryce", "-e", "DISPLAY=:0",
               CONTAINER, "bash", "-c", shell)
    deadline = time.monotonic() + 90
    while not all(ready(i) for i in range(1, count+1)):
        if time.monotonic() >= deadline:
            raise RuntimeError("Warm workers did not respond. See the background container logs and /tmp/fast-render-*.log")
        time.sleep(0.5)


def render(scene, output, size, count):
    width, height = size
    count = min(count, max(1, height//STRIPE))
    # Keep one unique job folder so an interrupted request cannot overwrite another job.
    with TemporaryDirectory(prefix="render-", dir=WORK) as job:
        job = Path(job)
        shutil.copyfile(scene, job / "scene.br3")
        win = f"E:\\{job.name}"

        def worker(index):
            rows = "-" if count == 1 else f"stripes:{count}:{index}:{STRIPE}"
            response = request(index+1, f"RENDER {win}\\scene.br3\t{win}\\part-{index}.bmp\t{width}\t{height}\t{rows}")
            if not response.startswith("OK"):
                raise RuntimeError(f"worker {index+1}: {response or 'empty response'}")

        started = time.monotonic()
        with ThreadPoolExecutor(max_workers=count) as pool:
            list(pool.map(worker, range(count)))
        image = Image.new("RGB", size)
        for index in range(count):
            with Image.open(job / f"part-{index}.bmp") as part:
                if part.size != size:
                    raise RuntimeError(f"worker {index+1} returned incorrect image dimensions")
                for top in range(index*STRIPE, height, count*STRIPE):
                    bounds = (0, top, width, min(height, top+STRIPE))
                    image.paste(part.crop(bounds), bounds[:2])
        output.parent.mkdir(parents=True, exist_ok=True)
        temporary = output.with_name(f".{output.name}.{uuid.uuid4().hex}")
        try:
            image.save(temporary, format="PNG")
            temporary.replace(output)
        finally:
            temporary.unlink(missing_ok=True)
        elapsed = time.monotonic()-started
    print(f"{count} worker(s): {elapsed:.2f}s → {output}", flush=True)
    return image, elapsed


def main():
    global CONTAINER, VOLUME, PORT
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scene", type=Path)
    parser.add_argument("--size", default="1080x1920")
    parser.add_argument("--workers", type=int, default=8, choices=range(1,17), metavar="1–16")
    parser.add_argument("--out", type=Path)
    parser.add_argument("--container", help="upstream GUI container name")
    parser.add_argument("--port-base", type=int,
                        help="one below the first loopback worker port")
    parser.add_argument("--benchmark", action="store_true")
    args = parser.parse_args()
    try:
        config_path = ROOT / "render.local.json"
        config = json.loads(config_path.read_text()) if config_path.is_file() else {}
        if not isinstance(config, dict) or set(config) - {"container", "port_base"}:
            raise ValueError("render.local.json accepts container and port_base")
        container = args.container if args.container is not None else config.get("container", "brycedock")
        port_base = args.port_base if args.port_base is not None else config.get("port_base", PORT)
        if not isinstance(container, str) or not container:
            raise ValueError("container must be a nonempty string")
        if type(port_base) is not int or not 1024 <= port_base <= 65519:
            raise ValueError("--port-base must leave room for 16 unprivileged ports")
        PORT = port_base
        if container != "brycedock":
            CONTAINER = f"{container}-fast-render"
            VOLUME = f"{CONTAINER}-data"
        width, height = map(int,args.size.lower().split("x"))
        if min(width,height) < 1:
            raise ValueError("size must be positive")
        if not args.scene.is_file() or args.scene.suffix.lower() != ".br3":
            raise ValueError("save your scene as a .br3 in Bryce first")
        output = args.out or args.scene.with_suffix(".png")
        if output.suffix.lower() != ".png":
            raise ValueError("--out must be a PNG path")
        STATE.mkdir(exist_ok=True)
        with (STATE/"lock").open("a") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            setup(container)
            start_workers(args.workers)
            if args.benchmark:
                first, one = render(args.scene, output.with_stem(output.stem+"-1-worker"), (width,height), 1)
                second, many = render(args.scene, output.with_stem(output.stem+f"-{args.workers}-workers"),
                                      (width,height), args.workers)
                differences = ImageChops.difference(first, second)
                changed = sum(pixel != (0,0,0) for pixel in differences.getdata())
                print(f"Speedup: {one/many:.2f}×. Differing pixels: {changed:,}/{width*height:,}.")
            else:
                render(args.scene, output, (width,height), args.workers)
    except (OSError, ValueError, RuntimeError) as error:
        parser.exit(1, f"render: {error}\n")


if __name__ == "__main__":
    main()
