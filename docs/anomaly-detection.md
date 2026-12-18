# Anomaly detection

The anomaly demo listens to a machine through the tag's microphone and reports every 2 s whether
it sounds NORMAL, shows an ANOMALY, or is switched off. It learned from recordings of normal
running only, so it needs no recordings of faults. Every decision is made on the tag, and raw
audio stays on the tag.

The demo is part of the `demo_apps` firmware, beside keyword spotting and fall detection. Its
model, reference data and settings arrive from the phone as one package in model slot 2, so a new
model needs no reflash.

## The test stand

![Pneumatic test stand with the AkidaTag mounted in the centre window](images_and_videos/anomaly/stand-photo.jpg)

The demo was built on a pneumatic test stand. A pump pushes air through two valved branches to an
open outlet. Opening or closing the valves and switching on the cooling fan change how the stand
runs, and all of these count as normal. A vibration motor bolted to the frame adds the fault. The
tag sits in the window at the centre of the stand.

## How a window flows through the tag

![A normal window and a vibration window through the pipeline](images_and_videos/anomaly/pipeline-two-windows.gif)

*A normal run and a vibration run, played one 2 s window at a time from 28 s of a run the model
never heard, scored by the same model and reference data that run on the tag. The scores in this
figure come from the model file run in Akida software on recorded audio, because the tag cannot be
fed a recording.*

| Step | What happens |
| --- | --- |
| 1. Listen | One microphone at 16 kHz is cut into 2 s windows of 32,000 samples. The microphone gain is set to `0x48`, +16 dB, while the demo runs and restored when it is stopped or the phone disconnects. A window that ends while the previous one is still being scored is dropped and sends no frame. |
| 2. Gate | The mean log-mel level of the bands where the machine is loud is compared with a gate level. Below it the window is MACHINE OFF: the chip is not run and the median history is cleared. |
| 3. Front end | 62 frames of 640 samples at a hop of 512 give 40 log-mel bands from 20 Hz to 4 kHz. Each band's mean over the window is subtracted, which keeps the change within the 2 s. Two extra identical rows carry each band's mean level over the window for bands centred at or above the package's level-row frequency, 1 kHz in the current package, and 0 for the bands below. The result is the network's 64 x 40 input bytes. |
| 4. Embed | One network on the AKD1500 turns the 64 x 40 bytes into 128 numbers. |
| 5. Score | The mean cosine distance from those 128 numbers to the nearest stored normal vectors, divided by a stored threshold. A score of 1.0 is the line. |
| 6. Decide | The state follows the median of the last several scores: ANOMALY above 1.0, NORMAL otherwise. One loud bang moves one score, not the median. |

A window that cannot be scored is sent as `17:E,-,-,-` and clears the median history. That happens
when the gate statistic is not finite, the inference fails, or the embedding or its score is not
usable. If the AKD1500 no longer holds the anomaly model, because something else programmed it,
the demo also stops and leaves the microphone running for whatever now uses it.

### Values carried by the package

The firmware reads these from the model package's trailer, so a new package can change them
without a firmware change, within the firmware's limits: at most 400 stored vectors of exactly
128 values, at most 8 neighbours and at most 32 scores in the median. The values below are those
of the current package.

| Setting | Current value |
| --- | --- |
| Stored normal vectors | 400, each 128 int8 values |
| Nearest neighbours scored | 2 |
| Threshold, cosine distance | 0.2169 |
| Scores in the median | 10, about 20 s of sound |
| Machine gate bands | 2,486 to 2,792 Hz |
| Machine gate level | -3.45 |
| Level rows | bands centred at or above 1,000 Hz |

### What the scores look like

![Normal and vibration windows placed on the reference map](images_and_videos/anomaly/normal-map.png)

*Each grey point is one stored normal vector, placed by the 2D map the package carries. The
BrainChip Connect app draws the same map from command 18. Normal windows land among the stored points and
vibration windows land outside them.*

![Window scores and their running median over one test run](images_and_videos/anomaly/score-over-time.png)

*One test run: normal running, then the vibration motor, then normal running. Each dot is one
window score and the line is the median of the last 10. Scored in Akida software on recorded audio.
Across the test runs the alarm came on 10 to 12 s after the motor started and cleared 10 to 16 s
after it stopped.*

## Build the model package

The package is built from an export directory that holds the converted model and
`anomaly_parameters.npz`. Create the git-ignored config `.env/demo_apps/anomaly.yaml`:

```yaml
app: demo_apps_anomaly
model_name: anomaly
output_dir: models/anomaly
model_url: models/anomaly_export/model_akida_2_17.fbz
anomaly_parameters: models/anomaly_export/anomaly_parameters.npz
```

Then convert the model and write the package:

```sh
./scripts/run.sh -d --fetch_model .env/demo_apps/anomaly.yaml --generate_info .env/demo_apps/anomaly.yaml
```

The result is `models/anomaly/anomaly.zip`. The `demo_apps_anomaly` profile places the model at
`0x301000`, sets synchronous inference and appends the trailer to `anomaly_program_data.bin`. The
trailer holds the settings above, the stored vectors, a self-test window with its expected score
and, when the `.npz` holds `reference_map_limits`, the 2D map as a version 2 trailer. The firmware
does not run the self-test window. The current package's program data is 116,648 bytes, of which
about 55 KB is the trailer. The trailer layout is described at the top of
`src/core/common/anomaly_app.cpp`.

`generate_info.py` refuses a model whose input is not 64 x 40 x 1, whose output is not 128 values
or that is an edge learning model. It does not check the parameter ranges, gate bands or stored
vectors the way the tag does, so it can build a package the tag refuses at install. Export directories hold recorded audio and model data, so keep
them under the ignored `models/` directory.

## Load and run it

Load `anomaly.zip` with BrainChip Connect, or send its files with `send_model_via_ble.py` as the
BLE transfer step in [src/README.md](../src/README.md) shows. Installing the package programs the
AKD1500 and checks the trailer, and nothing runs afterwards. The board does not program the anomaly
model at boot. Start the demo from the Anomaly Detection card in the app, which appears once an
anomaly model is stored.

A package the tag refuses at install stays stored, so its card still appears and a start answers
`8:ERR:failed`. Send a good package to replace it.

Only one demo holds the AKD1500 at a time. Starting anomaly detection stops keyword spotting or
fall detection, and stopping it starts nothing else. Anomaly detection stops when the phone
disconnects, and it has no shell commands.

**What you see.** While anomaly detection runs, the tag sends one frame for each window it
scores:

```text
17:<state>,<median>,<window>,<nearest rows>
```

The state is `N` or `A`. Each score is a percent of the threshold, capped at 999. The nearest rows
are the stored vectors the score was taken over, nearest first, such as `212;37`. A machine off
window reads `17:O,-,-,-` and a window that could not be scored reads `17:E,-,-,-`. Command 18
from the phone asks for the 2D map, which the tag sends from RAM as a multi-frame reply. The map
is loaded when the model is programmed, at install or at a start, so after a reboot the tag
answers `18:0,0;` until anomaly detection has been started. A start
that fails is answered with `8:ERR:no_model` when no anomaly model is stored, or `8:ERR:failed`.
The full protocol is in section 12 of the [developer guide](developer-guide.md).

The tag's LED shows the demo the way it shows the others: on a revision 2 tag the RGB LED is
yellow while anomaly detection runs and green for about three seconds after each ANOMALY window,
and on a revision 1 tag the red LED flashes for each one. See
[What the LEDs mean](user-guide.md#2-what-the-leds-mean).

## Safeguards

- The model's program data, trailer included, is CRC-checked during the transfer and again when
  the AKD1500 is programmed from it.
- A package whose trailer footer is missing or malformed, whose settings are out of range, which
  carries more than 400 stored vectors or a stored vector of zeros, or whose model shape is wrong,
  is refused at install and at start.
- A gate statistic that is not finite is never read as MACHINE OFF.

## Where the code lives

| Part | Files |
| --- | --- |
| Demo, trailer parsing, map reply | `src/core/common/anomaly_app.cpp`, `src/include/anomaly_app.h` |
| Front end, gate, scorer, median and result frame | `src/core/common/anomaly_core.c`, `src/include/anomaly_core.h` |
| Package tool | `src/utils/generate_info.py`, profile `demo_apps_anomaly` |

`anomaly_core.c` is plain C with no Zephyr dependency, so it builds on a PC. It is compiled with
`-ffp-contract=off`, set in `src/CMakeLists.txt` and in the host test build, so its float
arithmetic keeps the export's order. The firmware compiles C in strict C99 mode, where GCC does not
fuse a multiply and an add by default, so the kissfft FFT it calls is not fused on the tag either.

## Tests

Run the host tests inside the toolchain container, opened with `./scripts/run.sh -d -i`:

```sh
sh tests/host/run.sh
```

Set `ANOMALY_EXPORT_DIR` to add the golden test. For each golden window it compares the C front
end's input bytes and gate statistic with the export, and the window score taken from the
export's embedding with the export's score. Input bytes may differ by one count, on at most 8
bytes in all, and the gate statistic and score by 1e-4:

```sh
docker run --rm -e ANOMALY_EXPORT_DIR=models/anomaly_export -v "$(pwd):/akidatag" -w /akidatag \
  akidatag-ncs:v3.1.1-py3.12 sh tests/host/run.sh
```

## Results on the test stand

All results come from one test stand with faults made on purpose, scored in Akida software on
recorded audio with the current package.

- At a mounting position the model never heard, recorded weeks earlier, 12 of 12 vibration faults
  were caught, with no false alarms in about 39 minutes of normal running and valve changes.
- At a second location the model never heard, there were no false alarms in about 20 minutes with
  the fan off.

## Limits

- The model knows the normal running of the places it was recorded. Switching on the fan caused
  false alarms at locations it never heard. Record each site's normal states, including nearby
  equipment, before relying on it there.
- The current package was recorded with a hardware revision 1 tag. A revision 2 tag in its own
  case hears the stand differently, up to about 20 dB quieter from 1.7 to 3.8 kHz, so its gate
  never opens. Revision 2 needs its own recordings and export; the firmware does not change.
- A blocked exhaust was not detected. It needs a different signal or method.
- The demo uses one microphone and does not use on-device learning.
- The network's training is not part of this repository. The firmware takes any package that
  meets the input, output and trailer rules above.

## Further reading

- [Developer guide](developer-guide.md), section 12 on the Bluetooth interface.
- [BLE model transfer](ble-model-transfer.md), on how a model is sent and stored.
- [src/README.md](../src/README.md), the Anomaly Detection section and the model build config.

---

© 2026 BrainChip Holdings Ltd. All rights reserved.
