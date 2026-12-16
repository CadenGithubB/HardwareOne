#!/usr/bin/env python3
"""Save feature choices and build them through the ordinary board build path.

These small JSON files override board defaults. Dependency resolution stays in
System_BuildConfig.h; the real build compiler verifies the requested choices.
A file may also carry a "title" and a "summary": what the selection is for, in
plain words. They are shown by the lists and the guided setup and are not build
inputs.
"""

import argparse
import errno
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import tempfile

import gen_build_info

REPO = Path(__file__).resolve().parents[1]

# os.link errors that mean "this filesystem has no hard links" (exFAT, some
# SMB/NFS mounts) rather than "the destination exists".
NO_HARD_LINK_ERRNOS = {errno.EPERM, errno.ENOTSUP, errno.EOPNOTSUPP, errno.EXDEV, errno.EMLINK}
NAME = re.compile(r"[a-z0-9][a-z0-9_-]*\Z")


def checked_name(name):
    if not NAME.fullmatch(name):
        raise ValueError("names must contain only lowercase letters, digits, '-' or '_'")
    if name.endswith("-wdt-soak"):
        # build_board.sh --wdt-soak adds this suffix to the build directory; a
        # name ending in it would share that directory and inherit the soak.
        raise ValueError("names must not end in '-wdt-soak' (reserved for watchdog soak builds)")
    if name.endswith("-encrypted"):
        # Same for build_board.sh --encrypted, whose sdkconfig burns eFuses.
        raise ValueError("names must not end in '-encrypted' (reserved for encrypted builds)")
    return name


def config_path(name):
    return REPO / "configurations" / (checked_name(name) + ".json")


def build_dir(name):
    # tools/build_board.sh --wdt-soak / --encrypted export HW1_WDT_SOAK=1 /
    # HW1_ENCRYPTED=1 so those images keep their own directory (their
    # sdkconfig values stick). Same order as build_board.sh.
    suffix = "-encrypted" if os.environ.get("HW1_ENCRYPTED") == "1" else ""
    suffix += "-wdt-soak" if os.environ.get("HW1_WDT_SOAK") == "1" else ""
    return REPO / ("build-config-" + checked_name(name) + suffix)


def editable_choices():
    # Discover input names from the existing editable section, not a second
    # feature registry. Derived flags, pin maps and SDK settings are excluded.
    header = (REPO / "components/hardwareone/System_BuildConfig.h").read_text()
    marker = "// CHECKED-IN DEPLOYMENT PROFILE OVERRIDE"
    if header.count(marker) != 1:
        raise ValueError("cannot locate the editable feature section in System_BuildConfig.h")
    editable = header.split(marker, 1)[0]
    names = re.findall(r"^\s*#define\s+(\w+)\s+\d+\b", editable, re.MULTILINE)
    return {name for name in names if name.startswith(("ENABLE_", "CUSTOM_ENABLE_"))
            or name.endswith("_FEATURE_LEVEL")
            or name in ("DISPLAY_TYPE", "INPUT_DEVICE_TYPE", "IMU_DEVICE_TYPE", "IMU_BUS_DEFAULT",
                        # XIAO assembly: 0 = base board, 1 = Sense expansion fitted.
                        "XIAO_ESP32S3_SENSE_ENABLED")}


def sdk_choices():
    # This file is also the build's default policy; hardware/security settings
    # stay in board definitions and cannot be overridden by a feature selection.
    policy = (REPO / "config/sdkconfig.features.defaults").read_text()
    return set(re.findall(r"^(CONFIG_[A-Z0-9_]+)=[yn]$", policy, re.MULTILINE))


# SDK choices a board cannot change. The QT Py is a classic ESP32 whose image and
# RAM budget leave no room for the Bluedroid stack, so every QT Py configuration
# builds it out. A saved configuration may repeat the value but not contradict it.
BOARD_FIXED_SDK = {"qtpy_esp32": {"CONFIG_BT_ENABLED": False}}


def sdk_settings(config):
    """The SDK choices a build of this configuration applies: saved ones plus the board's fixed ones."""
    return {**config.get("sdkconfig", {}), **BOARD_FIXED_SDK.get(config["board"], {})}


def choice_schema():
    """Describe exactly the choices accepted by validation and the CLI."""
    features = {}
    for name in sorted(editable_choices()):
        maximum = 5 if name == "DISPLAY_TYPE" else 4 if name.endswith("_FEATURE_LEVEL") else (
            5 if name == "INPUT_DEVICE_TYPE" else 2 if name == "IMU_DEVICE_TYPE" else 1)
        # The IMU's chip has no "none" value: 0 fails the build's #error rules.
        minimum = 1 if name == "IMU_DEVICE_TYPE" else 0
        features[name] = {"type": "integer", "minimum": minimum, "maximum": maximum}
    return {"features": features,
            "sdkconfig": {name: {"type": "boolean"} for name in sorted(sdk_choices())}}


def board_choices():
    boards = {}
    for path in sorted((REPO / "boards").glob("*.defaults")):
        target = re.search(r"^#[ \t]*HW_TARGET:[ \t]*([A-Za-z0-9]+)[ \t]*$", path.read_text(), re.M)
        if target and NAME.fullmatch(path.stem):
            boards[path.stem] = target.group(1)
    return boards


DESCRIPTIONS = {"title": 60, "summary": 240}


def build_inputs(config):
    """The choices a build reads. A title or summary may change without touching a build."""
    return {key: value for key, value in config.items() if key not in DESCRIPTIONS}


def validate(config):
    if (not isinstance(config, dict) or not {"board", "features"} <= set(config)
            or set(config) - {"board", "features", "sdkconfig", *DESCRIPTIONS}):
        raise ValueError("configuration needs 'board', 'features', and optionally 'sdkconfig', "
                         "'title' and 'summary'")
    for key, limit in DESCRIPTIONS.items():
        text = config.get(key, "x")
        if (not isinstance(text, str) or not text.strip() or text != text.strip()
                or len(text) > limit or not text.isprintable()):
            raise ValueError(f"{key} must be one line of text, at most {limit} characters")
    board = config["board"]
    if not isinstance(board, str):
        raise ValueError("board must be a name")
    checked_name(board)
    if board not in board_choices():
        raise ValueError(f"unknown board: {board}")
    features = config["features"]
    if not isinstance(features, dict):
        raise ValueError("features must be an object of integer choices")
    schema = choice_schema()
    for key, value in features.items():
        if key not in schema["features"]:
            raise ValueError(f"{key}: unknown or derived feature; use an editable input")
        specification = schema["features"][key]
        minimum, maximum = specification["minimum"], specification["maximum"]
        if type(value) is not int or not minimum <= value <= maximum:
            raise ValueError(f"{key}: expected an integer from {minimum} to {maximum}")
    sdk = config.get("sdkconfig", {})
    if not isinstance(sdk, dict):
        raise ValueError("sdkconfig must be an object of boolean feature choices")
    for key, value in sdk.items():
        if key not in schema["sdkconfig"]:
            raise ValueError(f"{key}: not a selectable SDK feature; see config/sdkconfig.features.defaults")
        if type(value) is not bool:
            raise ValueError(f"{key}: SDK feature choices must be true or false")
    for key, value in BOARD_FIXED_SDK.get(board, {}).items():
        if sdk.get(key, value) != value:
            raise ValueError(f"{key}: {board} builds only with it {'on' if value else 'off'}")
    return config


def load(name):
    return validate(json.loads(config_path(name).read_text()))


def encode(config):
    return json.dumps(config, indent=2, sort_keys=True) + "\n"


def apply_changes(config, feature_sets=(), feature_unsets=(), sdk_sets=(), sdk_unsets=()):
    """Apply explicit choices to a copy; omitted choices continue to inherit."""
    validate(config)
    candidate = {"board": config["board"], "features": dict(config["features"])}
    if "sdkconfig" in config:
        candidate["sdkconfig"] = dict(config["sdkconfig"])
    candidate.update({key: config[key] for key in DESCRIPTIONS if key in config})
    feature_updates, sdk_updates = {}, {}
    for setting in feature_sets:
        key, separator, value = setting.partition("=")
        if not separator:
            raise ValueError("--set expects FEATURE=INTEGER")
        try:
            feature_updates[key] = int(value)
        except ValueError:
            raise ValueError(f"{key}: --set expects FEATURE=INTEGER") from None
    for setting in sdk_sets:
        key, separator, value = setting.partition("=")
        if not separator or value not in ("y", "n"):
            raise ValueError("--sdk expects CONFIG_FEATURE=y or CONFIG_FEATURE=n")
        sdk_updates[key] = value == "y"
    schema = choice_schema()
    for namespace, updates, removals in (
            ("features", feature_updates, set(feature_unsets)),
            ("sdkconfig", sdk_updates, set(sdk_unsets))):
        conflicts = updates.keys() & removals
        if conflicts:
            raise ValueError("cannot set and unset the same choice: " + ", ".join(sorted(conflicts)))
        for key in sorted(removals):
            if key not in schema[namespace]:
                raise ValueError(f"{key}: unknown {namespace} choice to unset")
        if updates:
            candidate.setdefault(namespace, {}).update(updates)
        for key in removals:
            candidate.get(namespace, {}).pop(key, None)
    return validate(candidate)


def check_build_board(name, board):
    snapshot = build_dir(name) / "configuration.json"
    if snapshot.exists() and json.loads(snapshot.read_text())["board"] != board:
        raise ValueError("saved configuration changed board; use a new configuration name")


def save_configuration(name, config, *, original=None):
    """Save validated choices, returning whether a file was created or changed.

    Pass the exact previously read text as original when editing. Stale text
    is rejected, including for a semantic no-op. With original=None this is a
    new configuration: publication fails if another file already has the name.
    """
    validate(config)
    path = config_path(name)
    check_build_board(name, config["board"])
    if original is not None:
        if not isinstance(original, str):
            raise ValueError("original must be the saved configuration's exact text")
        previous = validate(json.loads(original))
        if config["board"] != previous["board"]:
            raise ValueError("saved configuration changed board; use a new configuration name")
        if path.read_text() != original:
            raise ValueError("configuration changed while editing; retry with the current file")
        if config == previous:
            return False
    elif path.exists() or path.is_symlink():
        raise FileExistsError(f"configuration already exists: {path}")

    # Publish only after a complete write. Editing preserves the original
    # permissions; new files use the temporary file's private permissions.
    path.parent.mkdir(exist_ok=True)
    descriptor, temporary = tempfile.mkstemp(prefix=f".{path.name}.", suffix=".tmp", dir=path.parent)
    try:
        with os.fdopen(descriptor, "w", encoding="utf-8") as output:
            if original is not None:
                os.fchmod(output.fileno(), stat.S_IMODE(path.stat().st_mode))
            output.write(encode(config))
            output.flush()
            os.fsync(output.fileno())
        if original is not None and path.read_text() != original:
            raise ValueError("configuration changed while editing; retry with the current file")
        check_build_board(name, config["board"])
        if original is None:
            # Linking a completed same-directory file publishes atomically and
            # refuses a destination created by another caller while we wrote.
            try:
                os.link(temporary, path)
            except FileExistsError:
                raise
            except OSError as error:
                if error.errno not in NO_HARD_LINK_ERRNOS:
                    raise
                # No hard links here: reserve the name exclusively (a concurrent
                # creator still wins and is kept), then atomically replace the
                # empty reservation with the completed file.
                os.close(os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600))
                os.replace(temporary, path)
        else:
            os.replace(temporary, path)
    finally:
        Path(temporary).unlink(missing_ok=True)
    return True


def edit(name, feature_sets=(), feature_unsets=(), sdk_sets=(), sdk_unsets=(), *, dry_run=False):
    path = config_path(name)
    original = path.read_text()
    config = validate(json.loads(original))
    candidate = apply_changes(config, feature_sets, feature_unsets, sdk_sets, sdk_unsets)
    if dry_run:
        check_build_board(name, candidate["board"])
        print(encode(candidate), end="")
        return candidate
    changed = save_configuration(name, candidate, original=original)
    print(f"{'Updated' if changed else 'Unchanged'} {path.relative_to(REPO)}")
    return candidate


def catalog():
    """Plain names for boards and switches (tools/build_config_catalog.json); presentation only."""
    return json.loads(Path(__file__).with_name("build_config_catalog.json").read_text())


def list_choices(category, board=None):
    if category == "boards":
        described = catalog()["boards"]
        return [{"name": name, "target": target,
                 **{key: described[name][key] for key in ("title", "hardware") if key in described.get(name, {})}}
                for name, target in board_choices().items()]
    if category == "configurations":
        rows = []
        for path in sorted((REPO / "configurations").glob("*.json")):
            config = load(path.stem)
            if board in (None, config["board"]):
                rows.append({"name": path.stem, "board": config["board"],
                             **{key: config[key] for key in DESCRIPTIONS if key in config}})
        return rows
    namespace = "features" if category == "features" else "sdkconfig"
    return [{"name": name, **spec} for name, spec in choice_schema()[namespace].items()]


def show(name, *, as_json=False):
    config = load(name)
    if as_json:
        print(encode(config), end="")
        return
    print(f"Configuration: {name}\nBoard: {config['board']}")
    for key, label in (("title", "Title"), ("summary", "What it is for")):
        if key in config:
            print(f"{label}: {config[key]}")
    for namespace, label in (("features", "Feature overrides"), ("sdkconfig", "SDK overrides")):
        print(f"{label}:")
        choices = config.get(namespace, {})
        if not choices:
            print("  (none)")
        for key, value in sorted(choices.items()):
            shown = ("y" if value else "n") if namespace == "sdkconfig" else value
            print(f"  {key}={shown}")
    fixed = BOARD_FIXED_SDK.get(config["board"], {})
    if fixed:
        print("Fixed by the board:")
        for key, value in sorted(fixed.items()):
            print(f"  {key}={'y' if value else 'n'}")
    print("Unlisted choices inherit shared and board defaults at the source revision being built.")
    print("These are saved inputs; effective values require compiler verification with 'check'.")


def write_changed(path, text):
    # Keep mtimes stable on an incremental build; the manifest's freshness check
    # must not mistake an identical regenerated overlay for changed source.
    if not path.exists() or path.read_text() != text:
        path.write_text(text)


def prepare(name, board):
    config = load(name)
    if config["board"] != board:
        raise ValueError(f"{name} selects {config['board']}, not {board}")
    directory = build_dir(name)
    snapshot = directory / "configuration.json"
    check_build_board(name, board)
    directory.mkdir(parents=True, exist_ok=True)
    lines = ["// Generated by tools/build_config.py; edit configurations/" + name + ".json.",
             "#pragma once"]
    for key, value in sorted(config["features"].items()):
        lines.extend([f"#undef {key}", f"#define {key} {value}"])
    write_changed(directory / "features.h", "\n".join(lines) + "\n")
    sdk_lines = ["# Generated from configurations/" + name + ".json"]
    sdk_lines.extend(f"{key}={'y' if value else 'n'}"
                     for key, value in sorted(sdk_settings(config).items()))
    write_changed(directory / "sdkconfig.features", "\n".join(sdk_lines) + "\n")
    write_changed(snapshot, encode(build_inputs(config)))
    return config


def check(name):
    directory = build_dir(name)
    config = load(name)
    if (directory / "configuration.json").read_text() != encode(build_inputs(config)):
        raise ValueError("configuration changed; prepare and reconfigure the build first")
    sdk, sdk_path = gen_build_info.read_sdkconfig(str(directory))
    if sdk_path != str(directory / "sdkconfig"):
        raise ValueError("build-local sdkconfig is missing; reconfigure this saved configuration")
    failures = []
    for key, requested in sdk_settings(config).items():
        actual = sdk.get(key) == "y"
        if not sdk_path or requested != actual:
            failures.append(f"{key}: selected {'on' if requested else 'off'}, "
                            f"Kconfig resolved {'on' if actual else 'off'}")
    if failures:
        raise ValueError("SDK choices could not be applied:\n  " + "\n  ".join(failures))
    macros, error = gen_build_info.resolve_macros(str(directory))
    if error:
        raise ValueError(error)
    expected = directory / "features.h"
    # The wrapper may pass a logical (symlinked) checkout path while REPO is
    # resolved, so compare physical paths and name both when they differ.
    compiled = macros.get("configuration_header") or ""
    if not compiled or os.path.realpath(compiled) != os.path.realpath(expected):
        raise ValueError("compiler is not using this saved configuration; reconfigure the build\n"
                         f"  compiler uses: {compiled or '(no configuration header)'}\n"
                         f"  expected:      {expected}")
    failures = []
    for key, requested in config["features"].items():
        actual = macros["value"].get(key)
        if actual != str(requested):
            failures.append(f"{key}: selected {requested}, compiler resolved {actual or 'undefined'}")
    if failures:
        raise ValueError("choices were changed by board/dependency rules:\n  " +
                         "\n  ".join(failures) +
                         "\nCheck the corresponding rule in System_BuildConfig.h.")
    print(f"{name}: verified {len(config['features'])} feature input(s) and "
          f"{len(sdk_settings(config))} SDK choice(s)")
    return macros


def build(name, idf_args=()):
    """Run the existing board wrapper; no extra actions are added by default."""
    config = load(name)
    command = ["bash", str(REPO / "tools/build_board.sh"), config["board"],
               "--config", name] + list(idf_args)
    return subprocess.call(command)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    create = commands.add_parser("create", help="save choices based on board defaults or another configuration")
    create.add_argument("name")
    origin = create.add_mutually_exclusive_group(required=True)
    origin.add_argument("--board")
    origin.add_argument("--from", dest="base")
    create.add_argument("--set", action="append", default=[], metavar="FEATURE=INTEGER")
    create.add_argument("--sdk", action="append", default=[], metavar="CONFIG_FEATURE=y|n")
    listing = commands.add_parser("list", help="discover boards, configurations, or selectable inputs")
    listing.add_argument("category", choices=("boards", "configurations", "features", "sdk"))
    listing.add_argument("--board", help="with 'configurations': only those saved for this board")
    listing.add_argument("--json", action="store_true")
    display = commands.add_parser("show", help="inspect saved choices and inheritance")
    display.add_argument("name")
    display.add_argument("--json", action="store_true")
    update = commands.add_parser("edit", help="change choices or remove overrides to restore inheritance")
    update.add_argument("name")
    update.add_argument("--set", action="append", default=[], metavar="FEATURE=INTEGER")
    update.add_argument("--unset", action="append", default=[], metavar="FEATURE")
    update.add_argument("--sdk", action="append", default=[], metavar="CONFIG_FEATURE=y|n")
    update.add_argument("--unset-sdk", action="append", default=[], metavar="CONFIG_FEATURE")
    update.add_argument("--dry-run", action="store_true",
                        help="validate input syntax and preview JSON without saving; "
                             "dependency and resource checks require a build")
    for guided, text in (("new", "guided setup: pick a board, then what it does"),
                         ("configure", "the same guided setup; also edits a saved configuration")):
        configure = commands.add_parser(guided, help=text)
        configure.add_argument("name", nargs="?")
        source = configure.add_mutually_exclusive_group()
        source.add_argument("--board")
        source.add_argument("--from", dest="base")
        source.add_argument("--edit", action="store_true", help="edit an existing saved configuration")
    build_command = commands.add_parser("build", help="build a saved configuration")
    build_command.add_argument("name")
    build_command.add_argument("idf_args", nargs=argparse.REMAINDER)
    prep = commands.add_parser("prepare", help=argparse.SUPPRESS)
    prep.add_argument("name")
    prep.add_argument("board")
    verify = commands.add_parser("check", help="verify explicit choices with the configured build's compiler")
    verify.add_argument("name")
    args = parser.parse_args()
    try:
        if args.command == "create":
            config = build_inputs(load(args.base)) if args.base else {"board": args.board, "features": {}}
            config = apply_changes(config, feature_sets=args.set, sdk_sets=args.sdk)
            save_configuration(args.name, config)
            path = config_path(args.name)
            print(f"Saved {path.relative_to(REPO)}")
        elif args.command == "list":
            if args.board and args.category != "configurations":
                raise ValueError("--board applies to 'list configurations'")
            if args.board and args.board not in board_choices():
                raise ValueError(f"unknown board: {args.board}")
            rows = list_choices(args.category, args.board) if args.board else list_choices(args.category)
            if args.json:
                print(encode(rows), end="")
            else:
                for row in rows:
                    if args.category == "boards":
                        described = ": ".join(row[key] for key in ("title", "hardware") if key in row)
                        print("\t".join(filter(None, (row["name"], row["target"], described))))
                    elif args.category == "configurations":
                        described = ": ".join(row[key] for key in ("title", "summary") if key in row)
                        print("\t".join(filter(None, (row["name"], row["board"], described))))
                    elif args.category == "features":
                        print(f"{row['name']}\tinteger {row['minimum']}..{row['maximum']}")
                    else:
                        print(f"{row['name']}\tboolean (y|n)")
                if args.category in ("features", "sdk"):
                    print("Listed types and ranges describe accepted inputs; "
                          "backend and dependency validation runs during build.")
        elif args.command == "show":
            show(args.name, as_json=args.json)
        elif args.command == "edit":
            edit(args.name, args.set, args.unset, args.sdk, args.unset_sdk, dry_run=args.dry_run)
        elif args.command in ("new", "configure"):
            from build_config_wizard import run
            return run(sys.modules[__name__], args.name, board=args.board,
                       base=args.base, editing=args.edit)
        elif args.command == "prepare":
            prepare(args.name, args.board)
        elif args.command == "check":
            check(args.name)
        else:
            return build(args.name, args.idf_args)
    except (ValueError, OSError) as error:
        print(f"build_config: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
