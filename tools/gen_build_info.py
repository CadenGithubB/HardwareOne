#!/usr/bin/env python3
"""Generate BUILD_INFO.md for a build directory.

    tools/gen_build_info.py build-feathers3 [board-name] [deployment-selector]

Documents what a given firmware image actually contains: which feature flags
were on, which board/chip it targets, how big it is, and what tree it came
from. Written into the build dir so an image shipped or archived on its own
still explains itself.

Accuracy note: feature-flag values are resolved BY THE REAL COMPILER, using
the exact include paths and -D flags recorded in the build's
compile_commands.json. That means derived and expression-valued flags
(ENABLE_NEOPIXEL, ENABLE_MICROPHONE, ENABLE_HTTP_SERVER, per-sensor flags
that come from a level) report the value the build truly used -- not a
best-effort regex of the header.
"""

import json
import os
import re
import shlex
import subprocess
import sys
import tempfile
from datetime import datetime, timezone
from pathlib import Path

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# Macro families worth reporting, in display order. (prefix/exact, section)
SECTIONS = [
    ("Feature flags", lambda n: n.startswith("ENABLE_")),
    ("Custom selections", lambda n: n.startswith("CUSTOM_ENABLE_")),
    ("Levels & selection", lambda n: n.endswith("_FEATURE_LEVEL") or n in (
        "DISPLAY_TYPE", "INPUT_DEVICE_TYPE", "IMU_DEVICE_TYPE", "IMU_BUS_DEFAULT",
        "HW1_OTA_LAYOUT")),
    ("Board hardware", lambda n: n.startswith((
        "BOARD_", "NEOPIXEL_", "BATTERY_", "I2C_", "I2C2_", "MIC_", "SD_",
        "CAMERA_", "UART_LINK_", "USER_LED_")) or n in ("XIAO_ESP32S3_SENSE_ENABLED",)),
]

# sdkconfig keys that describe the chip/build environment.
WDT_SOAK_SUFFIX = "-wdt-soak"
# tools/build_board.sh --encrypted; comes before any -wdt-soak in the directory name.
ENCRYPTED_SUFFIX = "-encrypted"

SDKCONFIG_KEYS = [
    ("CONFIG_IDF_TARGET", "Chip target"),
    ("CONFIG_ARDUINO_VARIANT", "Arduino variant"),
    ("CONFIG_ESPTOOLPY_FLASHSIZE", "Flash size"),
    ("CONFIG_ESPTOOLPY_FLASHMODE_QIO", "Flash mode QIO"),
    ("CONFIG_SPIRAM", "PSRAM enabled"),
    ("CONFIG_SPIRAM_MODE_QUAD", "PSRAM quad mode"),
    ("CONFIG_SPIRAM_MODE_OCT", "PSRAM octal mode"),
    ("CONFIG_SPIRAM_TYPE_AUTO", "PSRAM type auto-detect"),
    ("CONFIG_BT_ENABLED", "Bluedroid BT stack"),
    ("CONFIG_ESP32S3_DATA_CACHE_LINE_64B", "64B data cache line"),
    ("CONFIG_COMPILER_OPTIMIZATION_PERF", "Optimize for performance"),
    ("CONFIG_SECURE_FLASH_ENC_ENABLED", "Flash encryption"),
    ("CONFIG_PARTITION_TABLE_CUSTOM_FILENAME", "Partition table"),
    ("CONFIG_ESP_TASK_WDT_PANIC", "Task watchdog panics"),
    ("CONFIG_ESP_TASK_WDT_TIMEOUT_S", "Task watchdog timeout (s)"),
]


def die(msg):
    print("gen_build_info: %s" % msg, file=sys.stderr)
    sys.exit(1)


def compiler_cmd_for_buildconfig(build_dir):
    """Return (argv_prefix, cwd) able to preprocess a stub in hardwareone's context."""
    ccj = os.path.join(build_dir, "compile_commands.json")
    if not os.path.exists(ccj):
        return None, None
    try:
        with open(ccj) as source:
            entries = json.load(source)
    except Exception:
        return None, None
    hw = [e for e in entries
          if os.sep + "hardwareone" + os.sep in e.get("file", "")
          and e.get("file", "").endswith((".cpp", ".c"))]
    if not hw:
        return None, None
    entry = hw[0]
    argv = shlex.split(entry.get("command", ""))
    out = []
    skip_next = False
    for i, tok in enumerate(argv):
        if skip_next:
            skip_next = False
            continue
        if tok in ("-o", "-MT", "-MF"):
            skip_next = True
            continue
        if tok in ("-c", "-MD"):
            continue
        if tok == entry["file"] or tok.endswith(entry["file"]):
            continue
        out.append(tok)
    return out, entry.get("directory", build_dir)


def deployment_header_from_argv(argv, macro="HW1_DEPLOYMENT_CONFIG_HEADER"):
    """Return the feature overlay header named by the compile command."""
    prefix = "-D%s=" % macro
    for token in argv:
        if token.startswith(prefix):
            value = token[len(prefix):].strip()
            # CMake emits a C string literal. shlex removes shell quoting but
            # deliberately leaves the quotes that form part of the macro.
            value = value.strip('"')
            return os.path.abspath(value) if value else None
    return None


def resolve_macros(build_dir, artifact_path=None):
    """Ask the real compiler for the resolved value of every interesting macro.

    Refuses to report anything if System_BuildConfig.h has been touched since
    the image was linked: flags are resolved from the header's CURRENT text, so
    a later run would confidently print values this image was never built with.
    Wrong values are worse than absent ones.
    """
    argv, cwd = compiler_cmd_for_buildconfig(build_dir)
    if not argv:
        return None, "compile_commands.json unavailable (build not configured?)"
    hdr = os.path.join(REPO, "components", "hardwareone", "System_BuildConfig.h")
    deployment_hdr = deployment_header_from_argv(argv)
    source_headers = [hdr]
    # SDK changes also alter derived flags. Do not report the new SDK's choices
    # as facts about an older image that has not been rebuilt yet.
    for sdk_input in ("sdkconfig", "sdkconfig.features", os.path.join("config", "sdkconfig.h")):
        sdk_input = os.path.join(build_dir, sdk_input)
        if os.path.isfile(sdk_input):
            source_headers.append(sdk_input)
    if deployment_hdr:
        if not os.path.isfile(deployment_hdr):
            return None, ("deployment feature overlay recorded by this build is missing: "
                          "%s" % deployment_hdr)
        source_headers.append(deployment_hdr)
    board_hdr = deployment_header_from_argv(argv, "HW1_BOARD_CONFIG_HEADER")
    if board_hdr:
        if not os.path.isfile(board_hdr):
            return None, ("board feature profile recorded by this build is missing: "
                          "%s" % board_hdr)
        source_headers.append(board_hdr)
    configuration_hdr = deployment_header_from_argv(argv, "HW1_FEATURE_CONFIG_HEADER")
    if configuration_hdr:
        if not os.path.isfile(configuration_hdr):
            return None, "saved configuration header is missing: %s" % configuration_hdr
        source_headers.append(configuration_hdr)
        snapshot = os.path.join(os.path.dirname(configuration_hdr), "configuration.json")
        if os.path.isfile(snapshot):
            source_headers.append(snapshot)
    if artifact_path and os.path.exists(artifact_path):
        changed = [path for path in source_headers
                   if os.path.getmtime(path) > os.path.getmtime(artifact_path)]
        if changed:
            names = ", ".join(os.path.relpath(path, REPO) for path in changed)
            return None, ("STALE — %s changed after this image was linked, so its "
                          "feature flags can no longer be recovered from current source. "
                          "Rebuild this board to regenerate an accurate manifest." % names)

    with tempfile.TemporaryDirectory() as td:
        # Pass 1: what is defined at all?
        stub1 = os.path.join(td, "dump1.cpp")
        with open(stub1, "w") as f:
            f.write('#include "%s"\n' % hdr)
        try:
            p1 = subprocess.run(argv + ["-dM", "-E", "-x", "c++", stub1],
                                cwd=cwd, capture_output=True, text=True, timeout=180)
        except Exception as e:
            return None, "preprocessor invocation failed: %s" % e
        if p1.returncode != 0:
            # Most likely cause: a build-configuration header has been edited
            # since this image was linked. Surface the compiler's own words.
            err = ""
            for line in p1.stderr.splitlines():
                clean = re.sub(r"\x1b\[[0-9;]*[A-Za-z]|\[\d+m\[K|\[K", "", line)
                m = re.search(r"(#error.*|error:.*)", clean)
                if m:
                    err = m.group(1).strip()
                    break
            return None, ("System_BuildConfig.h cannot resolve this configuration. "
                          "Compiler said: %s"
                          % (err or "(no detail)"))

        names = set()
        for line in p1.stdout.splitlines():
            m = re.match(r"#define\s+([A-Za-z_][A-Za-z0-9_]*)", line)
            if m:
                n = m.group(1)
                if any(pred(n) for _, pred in SECTIONS):
                    names.add(n)
        if not names:
            return None, "no HardwareOne macros found in preprocessor output"

        # Pass 2: resolve each to a concrete value. Booleans go through #if so
        # expression-valued flags (ENABLE_NEOPIXEL, ENABLE_MICROPHONE, ...)
        # report what the build really used; others expand in place.
        stub2 = os.path.join(td, "dump2.cpp")
        ordered = sorted(names)
        # NOTE: the macro NAME must be a string literal in the emitted marker.
        # Written bare it is itself macro-expanded, and the output line no
        # longer says which macro it describes.
        with open(stub2, "w") as f:
            f.write('#include "%s"\n' % hdr)
            for n in ordered:
                f.write("#if defined(%s)\n" % n)
                # Board names and voltage/divider constants are strings/floats,
                # which cannot appear in a preprocessor integer expression.
                if n.startswith(("ENABLE_", "CUSTOM_ENABLE_")):
                    f.write('#if %s\nHW1BOOL "%s" 1\n#else\nHW1BOOL "%s" 0\n#endif\n' % (n, n, n))
                f.write('HW1VAL "%s" %s\n' % (n, n))
                f.write("#endif\n")
        try:
            p2 = subprocess.run(argv + ["-E", "-P", "-x", "c++", stub2],
                                cwd=cwd, capture_output=True, text=True, timeout=180)
        except Exception as e:
            return None, "value pass failed: %s" % e
        if p2.returncode != 0:
            return None, "value pass failed: %s" % p2.stderr.strip()

        boolean, value = {}, {}
        for line in p2.stdout.splitlines():
            line = line.strip()
            mb = re.match(r'HW1BOOL\s+"(\w+)"\s+([01])$', line)
            if mb:
                boolean[mb.group(1)] = mb.group(2)
                continue
            mv = re.match(r'HW1VAL\s+"(\w+)"\s+(.*)$', line)
            if mv:
                value[mv.group(1)] = mv.group(2).strip()
        return {
            "bool": boolean,
            "value": value,
            "names": ordered,
            "deployment_header": deployment_hdr,
            "configuration_header": configuration_hdr,
        }, None


def read_sdkconfig(build_dir):
    cfg = {}
    path = os.path.join(build_dir, "sdkconfig")
    if not os.path.exists(path):
        return cfg, None
    with open(path, errors="replace") as source:
        lines = source.readlines()
    for line in lines:
        line = line.strip()
        m = re.match(r'^(CONFIG_[A-Z0-9_]+)=(.*)$', line)
        if m:
            cfg[m.group(1)] = m.group(2).strip('"')
        elif line.startswith("# CONFIG_") and line.endswith(" is not set"):
            cfg[line.split()[1]] = None
    return cfg, path


def git_provenance():
    def run(*a):
        try:
            return subprocess.run(a, cwd=REPO, capture_output=True, text=True,
                                  timeout=30).stdout.strip()
        except Exception:
            return ""
    commit = run("git", "rev-parse", "--short", "HEAD")
    desc = run("git", "log", "-1", "--pretty=%s")
    dirty = run("git", "status", "--porcelain")
    n_dirty = len([l for l in dirty.splitlines() if l.strip()])
    return commit, desc, n_dirty


def build_idf_path(build_dir):
    """The ESP-IDF tree this build was configured with (project_description.json, else IDF_PATH)."""
    pj = os.path.join(build_dir, "project_description.json")
    try:
        with open(pj) as source:
            recorded = json.load(source).get("idf_path") or ""
    except Exception:
        recorded = ""
    return recorded or os.environ.get("IDF_PATH", "")


def idf_provenance(idf_path, target=""):
    """Commit and local edits of the ESP-IDF tree; on esp32p4 also the PIE-fix state.

    Returns a dict with path, commit, describe, modified (tracked paths that
    differ from that commit, submodules included), error and pie. A tree that
    is not itself a git checkout (a release archive, or a directory that only
    sits inside some other repository) reports error instead of a commit.
    """
    info = {"path": idf_path, "commit": "", "describe": "", "modified": [], "error": "", "pie": ""}
    if not idf_path or not os.path.isdir(idf_path):
        info["error"] = "IDF_PATH not set or not a directory"
        return info

    def git(*args):
        try:
            p = subprocess.run(("git", "-C", idf_path) + args, capture_output=True,
                               text=True, timeout=120)
        except Exception:
            return None
        return p.stdout if p.returncode == 0 else None

    top = git("rev-parse", "--show-toplevel")
    if top is None or os.path.realpath(top.strip()) != os.path.realpath(idf_path):
        info["error"] = "not a git checkout; commit and local edits unknown"
    else:
        info["commit"] = (git("rev-parse", "HEAD") or "").strip()
        info["describe"] = (git("describe", "--tags", "--always") or "").strip()
        status = git("status", "--porcelain", "--untracked-files=no")
        if status is None or not info["commit"]:
            info["error"] = "git could not read the tree state"
        else:
            info["modified"] = [line[3:] for line in status.splitlines() if line.strip()]
    if target == "esp32p4":
        try:
            sys.path.insert(0, os.path.join(REPO, "tools", "p4"))
            import check_idf_pie
            info["pie"] = check_idf_pie.pie_state(Path(idf_path))[1]
        except Exception as e:
            info["pie"] = "PIE-fix state not checked: %s" % e
        finally:
            sys.path.remove(os.path.join(REPO, "tools", "p4"))
    return info


def artifact_info(build_dir):
    out = {}
    proj = None
    pj = os.path.join(build_dir, "project_description.json")
    if os.path.exists(pj):
        try:
            proj = json.load(open(pj))
        except Exception:
            proj = None
    name = (proj or {}).get("project_name", "hardwareone-idf")
    out["project"] = name
    out["version"] = (proj or {}).get("project_version", "")
    binp = os.path.join(build_dir, name + ".bin")
    if os.path.exists(binp):
        out["bin_path"] = os.path.relpath(binp, REPO)
        out["bin_bytes"] = os.path.getsize(binp)
    # App partition size — read THIS build's own partition table image.
    ptbin = os.path.join(build_dir, "partition_table", "partition-table.bin")
    csv_text = None
    if os.path.exists(ptbin):
        idf_path = (proj or {}).get("idf_path") or os.environ.get("IDF_PATH", "")
        gen = os.path.join(idf_path, "components",
                           "partition_table", "gen_esp32part.py")
        if os.path.exists(gen):
            try:
                p = subprocess.run([sys.executable, gen, ptbin],
                                   capture_output=True, text=True, timeout=60)
                if p.returncode == 0:
                    csv_text = p.stdout
                    out["part_source"] = "this build's partition-table.bin"
            except Exception:
                pass
    if csv_text is None:
        # The selected path is also recorded in this build's sdkconfig. This
        # remains authoritative when the IDF partition decoder is unavailable.
        sdkconfig = os.path.join(build_dir, "sdkconfig")
        if os.path.isfile(sdkconfig):
            for line in open(sdkconfig, errors="replace"):
                match = re.match(
                    r'^CONFIG_PARTITION_TABLE_FILENAME="([^"]+)"$',
                    line.strip(),
                )
                if not match:
                    continue
                configured = match.group(1)
                partition_path = (
                    configured
                    if os.path.isabs(configured)
                    else os.path.join(REPO, configured)
                )
                if os.path.isfile(partition_path):
                    csv_text = open(partition_path, errors="replace").read()
                    out["part_source"] = os.path.relpath(partition_path, REPO)
                break
    app_partitions = []
    for line in (csv_text or "").splitlines():
        if line.strip().startswith("#") or "," not in line:
            continue
        parts = [p.strip() for p in line.split(",")]
        if len(parts) >= 5 and parts[1] == "app":
            try:
                raw_size = parts[4]
                multiplier = 1
                if raw_size.upper().endswith("K"):
                    multiplier = 1024
                    raw_size = raw_size[:-1]
                elif raw_size.upper().endswith("M"):
                    multiplier = 1024 * 1024
                    raw_size = raw_size[:-1]
                app_partitions.append(
                    (parts[0], int(raw_size, 0) * multiplier)
                )
            except Exception:
                pass
    if app_partitions:
        # HardwareOne recovery layouts boot the golden updater from factory and
        # place the main firmware in ota_0. Ordinary layouts have only factory.
        selected = next(
            (part for part in app_partitions if part[0] == "ota_0"),
            app_partitions[0],
        )
        out["app_part_name"], out["app_part_bytes"] = selected
    return out


def deployment_is_ota(selector):
    """Read OTA_LAYOUT from the contract as text; no tooling import needed."""
    family, board = selector.split("/", 1)
    contract = os.path.join(REPO, "deployments", family, "boards", board, "contract.conf")
    try:
        with open(contract) as f:
            for line in f:
                if line.strip().startswith("OTA_LAYOUT="):
                    return line.strip().split("=", 1)[1] == "1"
    except OSError:
        pass
    return True


# ---------------------------------------------------------------------------
# Versions: the build-time half of the device's `versions` command
# (components/hardwareone/System_Versions.cpp). Same keys; values read from
# the same source constants, except `updater_built` (the updater this tree
# builds; the device's `updater` is the one in its factory slot). Values only
# the running device knows (that updater, the radio's ESP-NOW stack, the C6's
# reported Hosted and bridge versions) are left to `versions` on the device.
# ---------------------------------------------------------------------------

def _source(rel):
    with open(os.path.join(REPO, rel), errors="replace") as source:
        return source.read()


def _match(pattern, rel):
    m = re.search(pattern, _source(rel), re.M)
    if not m:
        raise ValueError("%s: no match for %s" % (rel, pattern))
    return m.group(1)


def _define(name, rel):
    return _match(r"^\s*#\s*define\s+%s\s+([^\s/]+(?:\s*[-+*]\s*[^\s/]+)*)" % name, rel)


def _int_expr(text):
    """Evaluate a plain integer #define value such as `(250 - 32)` or `1u`."""
    text = re.sub(r"(?<=\d)[uUlL]+\b", "", text)
    if not re.fullmatch(r"[\d\s()+\-*]+", text):
        raise ValueError("not a plain integer expression: %r" % text)
    return int(eval(text, {"__builtins__": {}}))


def define_from_argv(argv, name):
    """The value of -D<name>=... in a compile command, C string quotes removed."""
    prefix = "-D%s=" % name
    for token in argv or []:
        if token.startswith(prefix):
            return token[len(prefix):].strip().strip("\\").strip('"').strip("\\")
    return None


def source_versions(enabled, firmware="", argv=None, companion=False):
    """[(key, label, value)] for the items `versions` reports, as far as the
    source tree knows them. `enabled(name)` answers a resolved ENABLE_* flag
    or HW1_OTA_LAYOUT; `argv` is the hardwareone compile command."""
    hw = "components/hardwareone/"
    rows = []
    add = lambda key, label, value: rows.append((key, label, str(value)))
    add("firmware", "Firmware", firmware or "?")
    if enabled("HW1_OTA_LAYOUT"):
        add("ota_layout", "OTA layout", define_from_argv(argv, "HW1_OTA_LAYOUT_ID") or "?")
        semver = _match(r'^set\(HW1_UPDATER_SEMVER "([^"]+)"\)', "tools/updater/CMakeLists.txt")
        suffix = define_from_argv(argv, "HW1_OTA_VERSION_SUFFIX") or ""
        # Not the device's `updater` (the image in its factory slot): the
        # updater this tree builds, under its own key so the two never merge.
        add("updater_built", "Recovery updater built by this tree", semver + suffix)
        add("ota_manifest_format", "OTA manifest format", _int_expr(_define(
            "HW1_OTA_MANIFEST_FORMAT_VERSION", "components/hw1_ota_protocol/include/hw1_ota_protocol.h")))
        add("ota_manifest_reader", "OTA manifest reader", _int_expr(_define(
            "HW1_OTA_MANIFEST_READER_VERSION", "components/hw1_ota_protocol/include/hw1_ota_protocol.h")))
        # The device reports the number it recorded (never below its own); the
        # source tree knows the number this firmware records.
        add("ota_data_schema", "Stored data schema recorded for updates",
            _match(r"^constexpr uint32_t kStateSchema = (\d+);", hw + "System_ConfigLoad.h"))
    if enabled("ENABLE_ESPNOW"):
        wire = hw + "System_ESPNow_Wire.h"
        frame = _int_expr(_define("ESPNOW_V4_HEADER_LEN", wire)) + _int_expr(_define("ESPNOW_V4_MAX_PAYLOAD", wire))
        add("espnow", "ESP-NOW", "custom ESP-NOW v%d" % (1 if frame <= 250 else 2))
        add("espnow_wire", "ESP-NOW wire byte", _int_expr(_define("ESPNOW_V4_VERSION", wire)))
        identity = hw + "System_ESPNow_Identity.cpp"
        add("espnow_identity_file", "ESP-NOW identity file",
            _match(r"\bkIdentityFileVersion = (\d+);", identity))
        add("espnow_peer_file", "ESP-NOW peer files", _match(r"\bkPeerFileVersion = (\d+);", identity))
    if enabled("ENABLE_AUTOMATION"):
        add("automations_file", "Automations file",
            _match(r"^constexpr uint32_t kAutomationsFileVersion = (\d+);", hw + "System_Automation.h"))
    if enabled("ENABLE_MIGRATION_TOOL"):
        add("backup_format", "Backup bundle format",
            _match(r"^constexpr uint32_t kBackupFormatVersion = (\d+);", hw + "WebServer_MigrationTool.h"))
    add("state_schema", "Stored data schema",
        _match(r"^constexpr uint32_t kStateSchema = (\d+);", hw + "System_ConfigLoad.h"))
    if enabled("ENABLE_BLUETOOTH"):
        add("ble_console_channel", "BLE console channel",
            _match(r'kScInfo\[\]\s*=\s*"([^"]+)"', hw + "BLE_SecureChannel.cpp"))
    if enabled("ENABLE_BLUETOOTH") and enabled("ENABLE_BLE_PHONE_PIPE"):
        add("phone_link", "Phone link", "v" + _match(r"\bkVersion = (\d+)", hw + "BLE_PhonePipeCore.h"))
        add("phone_pipe_channel", "Phone pipe channel",
            _match(r'kPipeLabel\[\]\s*=\s*"([^"]+)"', hw + "BLE_PhoneSecureChannel.h"))
        add("phone_console_records", "Phone console records",
            "v" + _match(r"\bkInfoVersion = (\d+);", hw + "BLE_PhonePipeConsoleCore.h"))
    if enabled("ENABLE_UART_HOST_LINK"):
        add("uart_link", "UART link protocol",
            _match(r"^constexpr int kUartLinkProtocolVersion = (\d+);", hw + "System_UartLinkFraming.h"))
    if enabled("ENABLE_RASPBERRY_PI_HOST_POWER") or enabled("ENABLE_RASPBERRY_PI_HOST_FAN"):
        add("cm5_control", "CM5 control protocol",
            "v" + _match(r'kProtocolVersion = "(\d+)";', hw + "System_Cm5HostControl.cpp"))
    if companion:
        hosted = "components/esp_now_hosted/include/"
        add("c6_hosted_qualified", "C6 ESP-Hosted expected",
            _match(r'^#define HW1_C6_HOSTED_TAG "([^"]+)"', hosted + "esp_now_hosted_companion.h"))
        add("c6_bridge_wire_expected", "C6 bridge wire expected",
            _int_expr(_define("ESP_NOW_HOSTED_WIRE_VERSION", hosted + "esp_now_hosted_rpc.h")))
    if enabled("ENABLE_LOCAL_STT"):
        # stt_model_selection.h's order: Citrinet (the default), QuartzNet 15x5 gen2, QuartzNet 5x5.
        citrinet = enabled("ENABLE_STT_MODEL_CITRINET") and not enabled("ENABLE_STT_MODEL_QUARTZNET")
        gen2 = not citrinet and enabled("ENABLE_STT_MODEL_15X5_GEN2")
        selection = _source(hw + "stt/stt_model_selection.h")
        paths = re.findall(r'#define HW1_STT_MODEL_PATH "([^"]+)"', selection)
        if len(paths) != 3:  # the Citrinet, 15x5-gen2 and 5x5 branches' defaults
            raise ValueError("stt_model_selection.h: expected three default model paths")
        path = define_from_argv(argv, "HW1_STT_MODEL_PATH") or paths[0 if citrinet else 1 if gen2 else 2]
        ident = hw + ("stt/stt_model_identity_citrinet384.h" if citrinet else
                      "stt/stt_model_identity_15x5_gen2.h" if gen2 else "stt/stt_model_identity.h")
        sha = re.findall(r"0x([0-9a-fA-F]{2})", _match(r"kRawSha\[32\] = \{([^}]*)\}", ident))[:4]
        add("stt_model", "Local STT model", "%s sha %s" % (path.rsplit("/", 1)[-1], "".join(sha).lower()))
    add("idf", "ESP-IDF", define_from_argv(argv, "IDF_VER") or "?")
    arduino = "components/arduino/cores/esp32/esp_arduino_version.h"
    try:
        add("arduino", "Arduino core", ".".join(_define("ESP_ARDUINO_VERSION_%s" % part, arduino)
                                                 for part in ("MAJOR", "MINOR", "PATCH")))
    except (OSError, ValueError):
        add("arduino", "Arduino core", "?")
    return rows


def fmt_kb(n):
    return "%s bytes (%.1f KB)" % ("{:,}".format(n), n / 1024.0)


def main():
    if len(sys.argv) < 2:
        die("usage: gen_build_info.py <build-dir> [board] [deployment-selector]")
    build_dir = os.path.abspath(sys.argv[1])
    if not os.path.isdir(build_dir):
        die("no such build dir: %s" % build_dir)
    board = sys.argv[2] if len(sys.argv) > 2 else (
        os.path.basename(build_dir).replace("build-", "").removesuffix(WDT_SOAK_SUFFIX)
        .removesuffix(ENCRYPTED_SUFFIX) or "(default)")
    deployment = sys.argv[3] if len(sys.argv) > 3 else ""

    # tools/build_board.sh --wdt-soak builds in a directory ending in this
    # suffix (configuration names may not end in it; see build_config.py).
    wdt_soak = os.path.basename(build_dir).endswith(WDT_SOAK_SUFFIX)
    # Same for --encrypted (names may not end in it either).
    encrypted = os.path.basename(build_dir).removesuffix(WDT_SOAK_SUFFIX).endswith(ENCRYPTED_SUFFIX)
    art = artifact_info(build_dir)
    art_abs = os.path.join(REPO, art["bin_path"]) if art.get("bin_path") else None
    macros, macro_err = resolve_macros(build_dir, art_abs)
    configuration = None
    configuration_name = ""
    if macros and macros.get("configuration_header"):
        snapshot = os.path.join(os.path.dirname(macros["configuration_header"]), "configuration.json")
        if os.path.isfile(snapshot):
            with open(snapshot) as source:
                configuration = json.load(source)
            configuration_name = os.path.basename(build_dir).removeprefix("build-config-")
            if wdt_soak:
                configuration_name = configuration_name.removesuffix(WDT_SOAK_SUFFIX)
            if encrypted:
                configuration_name = configuration_name.removesuffix(ENCRYPTED_SUFFIX)
    cfg, cfg_path = read_sdkconfig(build_dir)
    commit, desc, n_dirty = git_provenance()
    idf = idf_provenance(build_idf_path(build_dir), cfg.get("CONFIG_IDF_TARGET", ""))
    now = datetime.now(timezone.utc).astimezone()

    L = []
    A = L.append
    identity = configuration_name or deployment or board
    A("# Build manifest — `%s`" % identity)
    A("")
    A("_Generated by `tools/gen_build_info.py` at build time. Regenerated on every")
    A("build; do not hand-edit._")
    A("")
    board_name = (macros or {}).get("value", {}).get("BOARD_NAME", "").strip('"') if macros else ""
    if board_name:
        A("**Board:** %s (`HW_BOARD=%s`)  " % (board_name, board))
    else:
        A("**Board:** `HW_BOARD=%s`  " % board)
    if deployment:
        A("**Deployment:** `%s`  " % deployment)
    if wdt_soak:
        A("**Watchdog soak build:** task watchdog panics, main loop subscribed  ")
    if encrypted:
        A("**Encrypted build:** flash + NVS encryption (Development mode); first boot burns eFuses  ")
    if configuration_name:
        A("**Saved configuration:** `configurations/%s.json`  " % configuration_name)
    A("**Chip:** %s  " % cfg.get("CONFIG_IDF_TARGET", "?"))
    A("**Built:** %s  " % now.strftime("%Y-%m-%d %H:%M:%S %Z"))
    if commit:
        dirty_note = " + %d uncommitted file(s)" % n_dirty if n_dirty else " (clean tree)"
        A("**Source:** `%s`%s — %s  " % (commit, dirty_note, desc))
    # The manifest may ship with an image: show the IDF path relative to ~, not the user's home.
    home = os.path.expanduser("~")
    if home not in ("", "~", os.sep):
        for key in ("path", "pie"):
            idf[key] = idf[key].replace(home + os.sep, "~" + os.sep)
    if idf["commit"]:
        idf_note = (" + %d locally modified path(s)" % len(idf["modified"])
                    if idf["modified"] else " (clean tree)")
        A("**ESP-IDF:** `%s` (`%s`)%s — `%s`  " % (idf["describe"] or "?", idf["commit"], idf_note,
                                                   idf["path"]))
    else:
        A("**ESP-IDF:** %s — `%s`  " % (idf["error"], idf["path"] or "?"))
    A("")
    if idf["modified"]:
        A("ESP-IDF paths that differ from its commit:")
        A("")
        for path in idf["modified"][:20]:
            A("- `%s`" % path)
        if len(idf["modified"]) > 20:
            A("- _... and %d more_" % (len(idf["modified"]) - 20))
        A("")
    if idf["pie"]:
        A("_%s_" % idf["pie"])
        A("")

    if art.get("bin_bytes"):
        A("## Artifact")
        A("")
        A("| | |")
        A("|---|---|")
        A("| Image | `%s` |" % art.get("bin_path", ""))
        A("| Size | %s |" % fmt_kb(art["bin_bytes"]))
        if art.get("app_part_bytes"):
            free = art["app_part_bytes"] - art["bin_bytes"]
            pct = 100.0 * free / art["app_part_bytes"]
            A("| App partition (`%s`) | %s |" % (art.get("app_part_name", "app"),
                                                 fmt_kb(art["app_part_bytes"])))
            A("| Free headroom | %s (%.1f%%) |" % (fmt_kb(free), pct))
        if art.get("version"):
            A("| Project version | `%s` |" % art["version"])
        A("")

    A("## Versions")
    A("")
    A("What this image must agree with, from the source constants (`versions` on the")
    A("device shows the same keys, plus what only the device can read: the updater in")
    A("its factory slot, the radio's ESP-NOW stack, the C6's reported versions).")
    A("`updater_built` is the updater this tree builds, not the one a device carries.")
    A("")
    if macros:
        flags = macros["bool"]
        layout = macros["value"].get("HW1_OTA_LAYOUT", "0")
        enabled = lambda name: (layout == "1") if name == "HW1_OTA_LAYOUT" else flags.get(name) == "1"
        try:
            rows = source_versions(enabled, art.get("version", ""), compiler_cmd_for_buildconfig(build_dir)[0],
                                   companion=cfg.get("CONFIG_ESP_WIFI_REMOTE_ENABLED") == "y")
        except (OSError, ValueError) as e:
            rows = None
            A("> **Not recorded.** %s" % e)
        if rows:
            A("| Item | Key | Value |")
            A("|---|---|---|")
            for key, label, value in rows:
                A("| %s | `%s` | `%s` |" % (label, key, value))
    else:
        A("> **Not recorded:** the feature flags are unknown (see below), so which items apply is too.")
    A("")

    if configuration:
        A("## Saved feature choices")
        A("")
        A("Unlisted choices inherit the board and shared defaults at the source revision above.")
        A("`configuration.json` and `features.h` in this build directory record its input.")
        A("Custom selectors also depend on their group/dependencies; see effective `ENABLE_*` flags below.")
        A("")
        A("| Input | Saved value | Resolved input |")
        A("|---|---|---|")
        for key, selected in sorted(configuration["features"].items()):
            A("| `%s` | %s | %s |" % (key, selected, macros["value"].get(key, "undefined")))
        A("")
        if configuration.get("sdkconfig"):
            A("| SDK feature | Selected | Kconfig result |")
            A("|---|---|---|")
            for key, selected in sorted(configuration["sdkconfig"].items()):
                A("| `%s` | %s | %s |" % (key, "on" if selected else "off",
                                            "on" if cfg.get(key) == "y" else "off"))
            A("")

    A("## Chip / SDK configuration")
    A("")
    A("| Setting | Value |")
    A("|---|---|")
    for key, label in SDKCONFIG_KEYS:
        if key in cfg:
            v = cfg[key]
            v = "off" if v is None else ("on" if v == "y" else v)
            A("| %s | `%s` |" % (label, v))
    A("")
    if cfg_path:
        A("_Source: `%s`_" % os.path.relpath(cfg_path, REPO))
        A("")

    if macros:
        for title, pred in SECTIONS:
            names = [n for n in macros["names"] if pred(n)]
            if not names:
                continue
            A("## %s" % title)
            A("")
            if title == "Feature flags":
                on = [n for n in names if macros["bool"].get(n) == "1"]
                off = [n for n in names if macros["bool"].get(n) == "0"]
                A("**Enabled (%d):**" % len(on))
                A("")
                for n in on:
                    A("- `%s`" % n)
                A("")
                A("**Disabled (%d):**" % len(off))
                A("")
                A(", ".join("`%s`" % n for n in off) if off else "_(none)_")
                A("")
            else:
                A("| Macro | Value |")
                A("|---|---|")
                for n in names:
                    val = macros["value"].get(n, "")
                    if val == n or val == "":
                        val = macros["bool"].get(n, "?")
                    A("| `%s` | `%s` |" % (n, val))
                A("")
    else:
        A("## Feature flags")
        A("")
        A("> **Not recorded.** %s" % macro_err)
        A("")
        A("Flags are deliberately omitted rather than guessed — this manifest reports")
        A("only what can be proven about the image above.")
        A("")

    variant_flags = (" --encrypted" if encrypted else "") + (" --wdt-soak" if wdt_soak else "")
    A("## Reproduce this build")
    A("")
    A("```bash")
    if configuration_name:
        A("python3 tools/build_config.py build %s%s" % (configuration_name, variant_flags))
    elif deployment:
        family, deployment_board = deployment.split("/", 1)
        if deployment_is_ota(deployment):
            A("HW1_OTA_SIGNING_KEY=/absolute/path/to/key.pem \\")
            A("  tools/build_deployment.sh %s %s" % (family, deployment_board))
        else:
            A("tools/build_deployment.sh %s %s   # factory-only: no signing key"
              % (family, deployment_board))
    else:
        A("tools/build_board.sh %s%s" % (board, variant_flags))
    A("```")
    A("")
    if configuration_name:
        A("Saved feature choices override the shared defaults and the board feature preset.")
        A("Edit `configurations/%s.json` to change these choices;" % configuration_name)
    elif deployment and macros and macros.get("deployment_header"):
        overlay = os.path.relpath(macros["deployment_header"], REPO)
        A("Feature defaults come from `components/hardwareone/System_BuildConfig.h` and")
        A("are overridden by the checked-in deployment policy `%s`;" % overlay)
    else:
        A("Feature flags come from `components/hardwareone/System_BuildConfig.h`")
        A("(edit the user-config section at the top);")
    A("board/chip settings come from")
    A("`boards/%s.defaults`. Values above were resolved by the compiler for this" % board)
    A("exact build, so they include derived flags, not just the literals in the header.")
    A("")

    out_path = os.path.join(build_dir, "BUILD_INFO.md")
    with open(out_path, "w") as f:
        f.write("\n".join(L) + "\n")
    print("gen_build_info: wrote %s" % os.path.relpath(out_path, REPO))
    if art.get("bin_bytes") and art.get("app_part_bytes"):
        print("Image: %s; app partition: %s; headroom: %s" % (
            fmt_kb(art["bin_bytes"]), fmt_kb(art["app_part_bytes"]),
            fmt_kb(art["app_part_bytes"] - art["bin_bytes"])))
    if macro_err:
        print("gen_build_info: warning: %s" % macro_err, file=sys.stderr)


if __name__ == "__main__":
    main()
