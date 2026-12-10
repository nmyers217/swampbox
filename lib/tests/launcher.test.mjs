import { describe, it, before, after } from "node:test";
import assert from "node:assert/strict";
import { execFileSync, spawn } from "node:child_process";
import crypto from "node:crypto";
import fs from "node:fs";
import http from "node:http";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const ROOT = path.resolve(__dirname, "../..");
const SRC_LAUNCHER = path.join(ROOT, "bin/swampbox");

function makePluginFixture(workDir) {
  const dir = fs.mkdtempSync(path.join(workDir, "plugin-"));
  fs.mkdirSync(path.join(dir, "bin"), { recursive: true });
  fs.mkdirSync(path.join(dir, "c/src"), { recursive: true });
  fs.mkdirSync(path.join(dir, "c/vendor"), { recursive: true });
  fs.copyFileSync(SRC_LAUNCHER, path.join(dir, "bin/swampbox"));
  fs.chmodSync(path.join(dir, "bin/swampbox"), 0o755);
  fs.copyFileSync(path.join(ROOT, "manifest.json"), path.join(dir, "manifest.json"));
  fs.writeFileSync(path.join(dir, "c/Makefile"), "release:\n\t@true\n");
  fs.writeFileSync(path.join(dir, "c/src/main.c"), "int main(void) { return 0; }\n");
  fs.writeFileSync(path.join(dir, "c/vendor/stub.h"), "/* mock vendor */\n");
  return dir;
}

function computeCSourceHash(pluginRoot) {
  return execFileSync(
    "bash",
    [
      "-euo",
      "pipefail",
      "-c",
      'cd "$1" && LC_ALL=C find c/Makefile c/src c/vendor -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum | sha256sum | awk \'{print $1}\'',
      "--",
      pluginRoot,
    ],
    { encoding: "utf8" }
  ).trim();
}

function makeTarball(workDir, binaryScript) {
  const stage = fs.mkdtempSync(path.join(workDir, "stage-"));
  const binPath = path.join(stage, "swampbox");
  fs.writeFileSync(binPath, binaryScript, { mode: 0o755 });
  const tarPath = path.join(stage, "swampbox-linux-x86_64.tar.gz");
  execFileSync("tar", ["-C", stage, "-czf", tarPath, "swampbox"]);
  const buf = fs.readFileSync(tarPath);
  const sha = crypto.createHash("sha256").update(buf).digest("hex");
  return { buf, sha };
}

function makeFakeHome(workDir, makeScript) {
  const home = fs.mkdtempSync(path.join(workDir, "home-"));
  const binDir = path.join(home, "fake-bin");
  fs.mkdirSync(binDir, { recursive: true });
  fs.writeFileSync(path.join(binDir, "make"), makeScript, { mode: 0o755 });
  return {
    home,
    binDir,
    dataDir: path.join(home, "xdg-data"),
    cacheDir: path.join(home, "xdg-cache"),
    runtimeDir: path.join(home, "xdg-runtime"),
  };
}

const FAKE_MAKE_BUILD = `#!/usr/bin/env bash
set -euo pipefail
build_dir=""
for arg in "$@"; do
  case "$arg" in
    BUILD_DIR=*) build_dir="\${arg#BUILD_DIR=}" ;;
  esac
done
mkdir -p "$build_dir/release"
cat <<'EOF' > "$build_dir/release/swampbox"
#!/usr/bin/env bash
echo "MAKE_FALLBACK_OK:$*"
EOF
chmod 755 "$build_dir/release/swampbox"
`;

const FAKE_MAKE_FORBIDDEN = `#!/usr/bin/env bash
echo "ERROR: make should not have been invoked" >&2
exit 99
`;

describe("bin/swampbox prebuilt release download & C11 make fallback", () => {
  let workDir;
  let pluginRoot;
  let launcherPath;
  let server;
  let baseUrl;
  let routes = {};
  let sourceHash;
  let goodTar;
  let badCompatTar;

  before(async () => {
    workDir = fs.mkdtempSync(path.join(os.tmpdir(), "swampbox-launcher-test-"));
    pluginRoot = makePluginFixture(workDir);
    launcherPath = path.join(pluginRoot, "bin/swampbox");
    sourceHash = computeCSourceHash(pluginRoot);

    goodTar = makeTarball(
      workDir,
      `#!/usr/bin/env bash
if [ "\${1:-}" = "--version" ]; then
  echo "swampbox 4.0.0"
  exit 0
fi
echo "PREBUILT_OK:$*"
`
    );

    badCompatTar = makeTarball(
      workDir,
      `#!/usr/bin/env bash
exit 127
`
    );

    server = http.createServer((req, res) => {
      const entry = routes[req.url];
      if (!entry) {
        res.writeHead(404);
        res.end("not found");
        return;
      }
      res.writeHead(200, { "Content-Type": "application/octet-stream" });
      res.end(entry);
    });

    await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));
    const { port } = server.address();
    baseUrl = `http://127.0.0.1:${port}`;
  });

  after(async () => {
    if (server) {
      await new Promise((resolve) => server.close(resolve));
    }
    if (workDir) {
      fs.rmSync(workDir, { recursive: true, force: true });
    }
  });

  function runLauncher(envDirs, extraEnv = {}, args = ["status"]) {
    return new Promise((resolve, reject) => {
      const child = spawn(launcherPath, args, {
        env: {
          ...process.env,
          PATH: `${envDirs.binDir}:${process.env.PATH}`,
          HOME: envDirs.home,
          XDG_DATA_HOME: envDirs.dataDir,
          XDG_CACHE_HOME: envDirs.cacheDir,
          XDG_RUNTIME_DIR: envDirs.runtimeDir,
          SWAMPBOX_RELEASE_URL: baseUrl,
          ...extraEnv,
        },
      });
      let stdout = "";
      let stderr = "";
      child.stdout.on("data", (chunk) => {
        stdout += chunk.toString();
      });
      child.stderr.on("data", (chunk) => {
        stderr += chunk.toString();
      });
      child.on("error", reject);
      child.on("close", (status) => resolve({ status, stdout, stderr }));
    });
  }

  it("downloads, verifies, installs, and caches matching prebuilt binary without make", async () => {
    routes = {
      "/source.sha256": `${sourceHash}\n`,
      "/SHA256SUMS": `${goodTar.sha}  swampbox-linux-x86_64.tar.gz\n`,
      "/swampbox-linux-x86_64.tar.gz": goodTar.buf,
    };

    const dirs = makeFakeHome(workDir, FAKE_MAKE_FORBIDDEN);
    const first = await runLauncher(dirs, {}, ["status"]);
    assert.equal(first.status, 0, first.stderr);
    assert.equal(first.stdout.trim(), "PREBUILT_OK:status");

    // Second run must hit the cached binary even when the server returns 404.
    routes = {};
    const second = await runLauncher(dirs, {}, ["toggle"]);
    assert.equal(second.status, 0, second.stderr);
    assert.equal(second.stdout.trim(), "PREBUILT_OK:toggle");
  });

  it("falls back to local C11 make build when source.sha256 does not match", async () => {
    routes = {
      "/source.sha256": `${"0".repeat(64)}\n`,
      "/SHA256SUMS": `${goodTar.sha}  swampbox-linux-x86_64.tar.gz\n`,
      "/swampbox-linux-x86_64.tar.gz": goodTar.buf,
    };

    const dirs = makeFakeHome(workDir, FAKE_MAKE_BUILD);
    const res = await runLauncher(dirs);
    assert.equal(res.status, 0, res.stderr);
    assert.equal(res.stdout.trim(), "MAKE_FALLBACK_OK:status");
  });

  it("rejects mismatched SHA256SUMS and falls back to local C11 build", async () => {
    routes = {
      "/source.sha256": `${sourceHash}\n`,
      "/SHA256SUMS": `${"f".repeat(64)}  swampbox-linux-x86_64.tar.gz\n`,
      "/swampbox-linux-x86_64.tar.gz": goodTar.buf,
    };

    const dirs = makeFakeHome(workDir, FAKE_MAKE_BUILD);
    const res = await runLauncher(dirs);
    assert.equal(res.status, 0, res.stderr);
    assert.equal(res.stdout.trim(), "MAKE_FALLBACK_OK:status");
    assert.match(res.stderr, /checksum verification failed/);
  });

  it("falls back to local C11 build when prebuilt binary fails --version smoke check", async () => {
    routes = {
      "/source.sha256": `${sourceHash}\n`,
      "/SHA256SUMS": `${badCompatTar.sha}  swampbox-linux-x86_64.tar.gz\n`,
      "/swampbox-linux-x86_64.tar.gz": badCompatTar.buf,
    };

    const dirs = makeFakeHome(workDir, FAKE_MAKE_BUILD);
    const res = await runLauncher(dirs);
    assert.equal(res.status, 0, res.stderr);
    assert.equal(res.stdout.trim(), "MAKE_FALLBACK_OK:status");
    assert.match(res.stderr, /compatibility check/);
  });

  it("falls back to local C11 build when release assets return 404", async () => {
    routes = {};
    const dirs = makeFakeHome(workDir, FAKE_MAKE_BUILD);
    const res = await runLauncher(dirs);
    assert.equal(res.status, 0, res.stderr);
    assert.equal(res.stdout.trim(), "MAKE_FALLBACK_OK:status");
  });

  it("skips prebuilt download when SWAMPBOX_FORCE_BUILD=1", async () => {
    routes = {
      "/source.sha256": `${sourceHash}\n`,
      "/SHA256SUMS": `${goodTar.sha}  swampbox-linux-x86_64.tar.gz\n`,
      "/swampbox-linux-x86_64.tar.gz": goodTar.buf,
    };

    const dirs = makeFakeHome(workDir, FAKE_MAKE_BUILD);
    const res = await runLauncher(dirs, { SWAMPBOX_FORCE_BUILD: "1" });
    assert.equal(res.status, 0, res.stderr);
    assert.equal(res.stdout.trim(), "MAKE_FALLBACK_OK:status");
  });

  it("cleans legacy v3 cargo-target cache after installing prebuilt binary", async () => {
    routes = {
      "/source.sha256": `${sourceHash}\n`,
      "/SHA256SUMS": `${goodTar.sha}  swampbox-linux-x86_64.tar.gz\n`,
      "/swampbox-linux-x86_64.tar.gz": goodTar.buf,
    };

    const dirs = makeFakeHome(workDir, FAKE_MAKE_FORBIDDEN);
    const legacyCargo = path.join(dirs.cacheDir, "ogremagi.swampbox/cargo-target");
    fs.mkdirSync(legacyCargo, { recursive: true });
    fs.writeFileSync(path.join(legacyCargo, "stale.rlib"), "stale");

    const res = await runLauncher(dirs, {}, ["status"]);
    assert.equal(res.status, 0, res.stderr);
    assert.equal(fs.existsSync(legacyCargo), false, "legacy cargo-target should be removed");
  });

  it("handles uninstall without downloading or building when binary is absent", async () => {
    routes = {};
    const dirs = makeFakeHome(workDir, FAKE_MAKE_FORBIDDEN);
    // Stub systemctl so test never touches the host user's running daemon.
    fs.writeFileSync(path.join(dirs.binDir, "systemctl"), "#!/usr/bin/env bash\nexit 0\n", { mode: 0o755 });

    const dataApp = path.join(dirs.dataDir, "ogremagi.swampbox");
    const cacheApp = path.join(dirs.cacheDir, "ogremagi.swampbox");
    const runApp = path.join(dirs.runtimeDir, "ogremagi.swampbox");
    for (const d of [dataApp, cacheApp, runApp]) {
      fs.mkdirSync(d, { recursive: true });
      fs.writeFileSync(path.join(d, "dummy"), "x");
    }

    const res = await runLauncher(dirs, {}, ["uninstall"]);
    assert.equal(res.status, 0, res.stderr);
    assert.match(res.stdout, /Swampbox daemon stopped/);
    assert.equal(fs.existsSync(dataApp), false);
    assert.equal(fs.existsSync(cacheApp), false);
    assert.equal(fs.existsSync(runApp), false);
  });
});
