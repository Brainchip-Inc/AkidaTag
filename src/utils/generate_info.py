import argparse
import json
import math
import os
import struct
import sys
import zlib

import yaml

from model_bundle import write_bundle_zip
from model_config import load_model_config, require_keys, resolve_args


def _load_shapes(output_dir, prefix):
    """Read the shapes sidecar written by fetch_model.py.

    Returns (input_shape, output_shape, is_el). Exits if the sidecar is missing,
    since the shapes come from the converted model and cannot be reconstructed here.
    """
    path = os.path.join(output_dir, f"{prefix}_shapes.json")
    if not os.path.exists(path):
        sys.exit(
            f"Error: shapes sidecar not found: {path}\n"
            f"Run fetch_model.py first to convert the model and emit {prefix}_shapes.json."
        )
    with open(path) as f:
        d = json.load(f)
    input_shape = list(d.get("input_shape", []))
    output_shape = list(d.get("output_shape", []))
    is_el = bool(d.get("is_el", False))
    print(
        f"Loaded shapes from {path}: input={input_shape} output={output_shape} is_el={is_el}"
    )
    return input_shape, output_shape, is_el


def _build_demo_apps(args, input_shape, output_shape, is_el):
    """Build the demo_apps info.yaml metadata dict (consumed by send_model_via_ble.py
    and the firmware at upload time)."""
    if str(args.inference_mode).lower() not in ("sync", "async"):
        sys.exit(
            f"Error: inference_mode must be 'sync' or 'async', got "
            f"'{args.inference_mode}'"
        )
    npc = int(args.neurons_per_class) if args.neurons_per_class else 1
    num_classes = 0
    if output_shape:
        if is_el and npc > 0:
            num_classes = int(output_shape[-1] / npc)
        else:
            num_classes = int(output_shape[-1])

    return {
        "app": args.prefix,
        "flash_address": str(args.flash_address),
        "input_shape": list(input_shape) if input_shape else [],
        "output_shape": list(output_shape) if output_shape else [],
        "mfcc_fs": float(args.mfcc_fs),
        "silence_class": int(args.silence_class),
        "unknown_class": int(args.unknown_class),
        "inference_mode": args.inference_mode,
        "edge_learning": {
            "enabled": is_el,
            "num_classes": num_classes,
            "num_el_classes": int(args.num_el_classes) if is_el else 0,
            "num_neurons": npc,
        },
    }


# The anomaly slot's flash address, clear of the keyword (0x101000) and fall (0x201000) models.
ANOMALY_FLASH_ADDRESS = "0x301000"
ANOMALY_TRAILER_FLOATS = (
    "frame_scale_low",
    "frame_scale_high",
    "level_scale_low",
    "level_scale_high",
    "level_rows_min_hz",
    "machine_gate_low_hz",
    "machine_gate_high_hz",
    "machine_gate_level",
    "threshold",
)
# The export's .npz keeps its own key names for these trailer fields.
ANOMALY_NPZ_KEYS = {
    "machine_gate_low_hz": "pump_gate_low_hz",
    "machine_gate_high_hz": "pump_gate_high_hz",
    "machine_gate_level": "pump_gate_level",
}
# MAX_REFERENCE_ROWS in src/core/common/anomaly_app.cpp
ANOMALY_MAX_REFERENCE_ROWS = 400
TRAILER_FOOTER = struct.Struct("<4sHHII")


def build_anomaly_trailer(parameters_path):
    """The trailer bytes for the anomaly export's parameters npz. The layout is the one
    anomaly_app.cpp reads: a body of nine float32, four uint16, the int8 reference rows, the
    uint8 64 x 40 self test input and its float32 score and, when the npz has
    reference_map_limits, the map as int16 x, y per row in 1/1024 of the limit; then the footer
    "ANR1", version 1, or 2 with the map, 0, body length, CRC-32 of the body."""
    import numpy  # only this profile needs numpy

    parameters = numpy.load(parameters_path)
    rows = parameters["reference_int8"]
    self_test_input = parameters["self_test_input"]
    if rows.dtype != numpy.int8 or rows.ndim != 2 or rows.shape[1] != 128:
        sys.exit(
            f"Error: reference_int8 must be int8 [rows, 128], got {rows.dtype} {rows.shape}"
        )
    if not 1 <= len(rows) <= ANOMALY_MAX_REFERENCE_ROWS:
        sys.exit(f"Error: {len(rows)} reference rows, the firmware takes 1 to 400")
    if self_test_input.dtype != numpy.uint8 or self_test_input.shape != (64, 40):
        sys.exit("Error: self_test_input must be uint8 [64, 40]")
    body = (
        struct.pack(
            "<9f",
            *(
                float(parameters[ANOMALY_NPZ_KEYS.get(name, name)])
                for name in ANOMALY_TRAILER_FLOATS
            ),
        )
        + struct.pack(
            "<4H",
            int(parameters["neighbour_count"]),
            int(parameters["median_window_count"]),
            128,
            len(rows),
        )
        + rows.tobytes()
        + self_test_input.tobytes()
        + struct.pack("<f", float(parameters["self_test_window_score"]))
    )
    version = 1
    if "reference_map_limits" in parameters:
        map_units = numpy.rint(
            parameters["reference_map_limits"].astype(numpy.float64) * 1024
        )
        if (
            map_units.shape != (len(rows), 2)
            or not (numpy.abs(map_units) <= 32767).all()
        ):
            sys.exit(
                "Error: reference_map_limits must be [rows, 2] and within +-32 limits"
            )
        body += map_units.astype("<i2").tobytes()
        version = 2
    return body + TRAILER_FOOTER.pack(b"ANR1", version, 0, len(body), zlib.crc32(body))


def _append_anomaly_trailer(program_data_path, parameters_path):
    """Replace any trailer on the program data with one built from the parameters npz."""
    trailer = build_anomaly_trailer(parameters_path)
    with open(program_data_path, "rb") as f:
        program_data = f.read()
    magic, _, _, old_body_length, _ = TRAILER_FOOTER.unpack(
        program_data[-TRAILER_FOOTER.size :]
    )
    if magic == b"ANR1":  # a trailer from an earlier run
        program_data = program_data[: -TRAILER_FOOTER.size - old_body_length]
    with open(program_data_path, "wb") as f:
        f.write(program_data + trailer)
    print(f"Anomaly trailer of {len(trailer)} bytes appended to {program_data_path}")


def _build_demo_apps_anomaly(args, input_shape, output_shape, is_el):
    """Build the anomaly model's info.yaml dict, and append the trailer to its program data."""
    if list(input_shape) != [64, 40, 1] or math.prod(output_shape) != 128 or is_el:
        sys.exit(
            f"Error: an anomaly model takes 64 x 40 x 1 and gives 128 values, got "
            f"{input_shape} and {output_shape}"
        )
    _append_anomaly_trailer(
        os.path.join(args.output_dir, f"{args.prefix}_program_data.bin"),
        args.anomaly_parameters,
    )
    # The keyword-only fields carry 0, so every model's info.yaml has the same keys.
    return {
        "app": args.prefix,
        "flash_address": ANOMALY_FLASH_ADDRESS,
        "input_shape": list(input_shape),
        "output_shape": list(output_shape),
        "mfcc_fs": 0.0,
        "silence_class": 0,
        "unknown_class": 0,
        "inference_mode": "sync",
        "edge_learning": {
            "enabled": False,
            "num_classes": 128,
            "num_el_classes": 0,
            "num_neurons": 1,
        },
    }


# Per-app profiles. Each entry declares which CLI args the app requires and the
# builder that turns args + model shapes into the info.yaml dict. Add new apps
# (health_monitoring, security, ...) here; another app's info.yaml may carry
# different fields, hardcode values, or not be needed at all.
APP_PROFILES = {
    "demo_apps": {
        "required": [
            "flash_address",
            "neurons_per_class",
            "num_el_classes",
            "mfcc_fs",
            "silence_class",
            "unknown_class",
            "inference_mode",
        ],
        "builder": _build_demo_apps,
    },
    "demo_apps_anomaly": {
        "required": ["anomaly_parameters"],
        "builder": _build_demo_apps_anomaly,
    },
}


def generate_info(args):
    profile = APP_PROFILES.get(args.app)
    if profile is None:
        sys.exit(
            f"Error: unknown app '{args.app}'. "
            f"Available: {', '.join(sorted(APP_PROFILES))}"
        )

    # Validate the args this app profile requires (parsed as optional above so the
    # required set can differ per app). int args default to None, so 0 is allowed.
    missing = [
        f"--{name}" for name in profile["required"] if getattr(args, name, None) is None
    ]
    if missing:
        sys.exit(f"Error: app '{args.app}' requires: {' '.join(missing)}")

    input_shape, output_shape, is_el = _load_shapes(args.output_dir, args.prefix)
    data = profile["builder"](args, input_shape, output_shape, is_el)

    yaml_path = os.path.join(args.output_dir, "info.yaml")
    with open(yaml_path, "w") as f:
        yaml.dump(data, f, default_flow_style=False, sort_keys=False)
    print(f"Info YAML written to {yaml_path}")
    return yaml_path


# Maps the args namespace generate_info() reads to config keys. All default to
# None so the per-profile `required` validation reports any missing config keys.
# The profile is selected by the config's `app` key.
_CONFIG_SCHEMA = {
    "app": ("app", None),
    "output_dir": ("output_dir", None),
    "prefix": ("model_name", None),
    "flash_address": ("flash_address", None),
    "neurons_per_class": ("neurons_per_class", None),
    "num_el_classes": ("num_el_classes", None),
    "mfcc_fs": ("mfcc_fs", None),
    "silence_class": ("silence_class", None),
    "unknown_class": ("unknown_class", None),
    "inference_mode": ("inference_mode", None),
    "anomaly_parameters": ("anomaly_parameters", None),
}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(
        description="Generate an app-specific info.yaml from a converted model's "
        "shapes sidecar (produced by fetch_model.py), then bundle it with the "
        "two bin files into the .zip the phone app reads. No Akida SDK "
        "required. All parameters (including the app profile) come from "
        "--config; see .env/<app>/<model>.yaml (schema in src/README.md)."
    )
    parser.add_argument(
        "--config",
        required=True,
        help="Path to the model config YAML (.env/<app>/<model>.yaml)",
    )
    args = parser.parse_args()

    cfg = load_model_config(args.config)
    require_keys(cfg, args.config, ["app", "model_name", "output_dir"])
    resolved = resolve_args(cfg, _CONFIG_SCHEMA)
    generate_info(resolved)
    zip_path = write_bundle_zip(resolved.output_dir, resolved.prefix)
    print(f"Model bundle written to {zip_path}")
