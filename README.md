# BryceDock Fast Render

Render a saved Bryce 3 scene using multiple CPU workers. It runs alongside [BryceDock](https://github.com/RaymonDev/BryceDock) and saves a PNG next to your scene.

## Setup

Start BryceDock and finish setting up Bryce. On the same Linux or WSL host, run:

```sh
python3 -m pip install -r requirements.txt
./build.sh
```

Save your scene as a `.br3` in Bryce, then run:

```sh
./render.sh ../BryceDock/projects/scene.br3 --size 1080x1920 --workers 8
```

Add `--benchmark` to compare one worker against eight. The first run sets up the background workers. To stop them, run `docker stop brycedock-fast-render`.

This was tested with the 32-bit Bryce 3 executable from BryceDock on x86-64 Docker. Bring your own Bryce installation.

<details>
<summary>Using a second BryceDock installation?</summary>

Put the container name and a free port block in `render.local.json` beside `render.sh`:

```json
{"container": "brycedock-install-test", "port_base": 19400}
```

You can also pass `--container` and `--port-base` directly.
</details>
