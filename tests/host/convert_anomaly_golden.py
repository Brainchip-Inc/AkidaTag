"""Convert an anomaly export into the two files test_anomaly_core reads.

    python3 convert_anomaly_golden.py <export directory> <output directory>

- golden_windows.bin: uint32 window count, then per window int16[32000] audio, uint8[64][40]
  model input, float32[128] embedding, float32 window score and float32 machine gate statistic.
  Little-endian, no padding.
- anomaly_trailer.bin: the trailer generate_info.py appends to the model's program data.

The golden windows hold recorded audio, so the output directory belongs under the ignored
models/ directory.
"""

import os
import struct
import sys

import numpy

sys.path.insert(
    0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../src/utils")
)

from generate_info import build_anomaly_trailer  # noqa: E402

export_directory, output_directory = sys.argv[1:]
golden = numpy.load(os.path.join(export_directory, "golden_windows.npz"))
os.makedirs(output_directory, exist_ok=True)
with open(os.path.join(output_directory, "golden_windows.bin"), "wb") as f:
    f.write(struct.pack("<I", len(golden["audio_int16"])))
    for window in range(len(golden["audio_int16"])):
        f.write(golden["audio_int16"][window].astype("<i2").tobytes())
        f.write(golden["input_uint8"][window].astype(numpy.uint8).tobytes())
        f.write(golden["embedding"][window].astype("<f4").tobytes())
        f.write(
            struct.pack(
                "<2f",
                golden["window_score"][window],
                golden["pump_gate_statistic"][window],
            )
        )
with open(os.path.join(output_directory, "anomaly_trailer.bin"), "wb") as f:
    f.write(
        build_anomaly_trailer(os.path.join(export_directory, "anomaly_parameters.npz"))
    )
