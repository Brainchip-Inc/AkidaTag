"""Hardware regression test for the edge-learning BLE commands (AkidaTag board).

Guards two defects on the path from the phone's edge-learning toggle to the
AKD1500, each of which reset the board:

  - a toggle that arrived while the application was stopped jumped through the
    empty STATE_STOPPED entry of the state table (it now starts edge learning);
  - a toggle that arrived while inference was running put the AKD1500 into
    learn mode from the BT RX thread with no wake reference, so the GATT write
    never returned and the watchdog fired 8 s later.

Everything asserted here is visible on the BLE link, so no serial console is
needed: a reset shows up as a dropped connection, and a live board answers
CMD_APP_INFO. Every command is held for longer than the watchdog period before
the board is declared alive, and the toggle is repeated in both directions and
in a rapid burst because a handler that survives once is not a fixed handler.

After each step that changes it, the board's state report (CMD_KWS_STATE) must
show the state the step leads to, and a class label must be stored and read
back, or refused for the right reason.

The last phase drives the state machine into a learning session and back out,
which the board confirms with its learning-started acknowledgement. Nothing is
spoken at the board: whether a keyword registers depends on the room and the
speaker, so that stays a manual check. Leaving the session resets the learned
classes, so run this only on a board whose learned classes can go.

Requires an edge-learning model on the board; with any other model the firmware
refuses every edge-learning command and nothing here can pass.

Given the plain and the edge-learning model packages, the .zip files the phone
installs, a last phase replays model installs around edge learning: plain, edge
learning, a class learned, plain while edge learning is on, then edge learning
again. Every install must be confirmed with no reset, end edge learning, and
report the classes of the model installed, and the class learned on the
edge-learning model must come back, learned and labelled, when that model is
installed again. Learning needs a keyword said at the board five times when the
test asks for it. The phase leaves the edge-learning model installed with its
learned classes reset.
"""

import argparse
import asyncio
import os
import sys
import tempfile
import time
import zipfile
from pathlib import Path

import yaml

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import send_model_via_ble as ref  # noqa: E402

from bleak import BleakClient, BleakScanner  # noqa: E402

NUS_RX_CHAR_UUID = "6e400002-b5a3-f393-e0a9-e50e24dcca9e"
NUS_TX_CHAR_UUID = "6e400003-b5a3-f393-e0a9-e50e24dcca9e"
EDGE_CMD_CHAR_UUID = "f000bb10-0111-9000-c000-000000000000"
EDGE_ACK_CHAR_UUID = "f000bb12-0111-9000-c000-000000000000"

CMD_APP_INFO = 5
CMD_DEPLOY_START = 8
CMD_DEPLOY_STOP = 10
CMD_KWS_STATE = 15
ACK_DONE = 0xAA
FRAME_SINGLE = 0
FRAME_MF_START = 1
FRAME_MF_LAST = 3

EDGE_TOGGLE = 0
EDGE_START_LEARNING = 1
EDGE_RESET_LEARNED = 2
EDGE_NEXT_CLASS = 3
ACK_LEARNING_START = 0xA6
ACK_LEARNING_DONE = 0xA7
LEARN_UTTERANCES = 5
LEARN_TIMEOUT_S = 120.0
LEARNED_LABEL = "Install Tag"

# CONFIG_APP_WDT_TIMEOUT_MS in prj.conf. A handler that hangs the BT RX thread
# resets the board within this, so holding longer is what proves it did not.
WATCHDOG_S = 8.0
HOLD_S = WATCHDOG_S + 4.0
WRITE_TIMEOUT_S = 3.0
ANSWER_TIMEOUT_S = 5.0


class BoardLink:
    """One BLE connection to the board with its notifications queued."""

    def __init__(self, device):
        """Prepare a link to `device`; nothing is connected until connect()."""
        self.client = BleakClient(
            device, disconnected_callback=self._on_disconnect, timeout=20.0
        )
        self.nus_frames = asyncio.Queue()
        self.edge_acks = asyncio.Queue()
        self.disconnected = asyncio.Event()
        self.started = time.monotonic()

    def stamp(self):
        """Return seconds since the link was created, for the log."""
        return f"{time.monotonic() - self.started:7.3f}"

    def _on_disconnect(self, _client):
        """Record that the board dropped the link."""
        print(f"{self.stamp()} link dropped")
        self.disconnected.set()

    def _on_nus(self, _sender, data):
        """Queue one frame notified on the Nordic UART service."""
        frame = bytes(data).decode(errors="replace")
        print(f"{self.stamp()} NUS {frame.strip()!r}")
        self.nus_frames.put_nowait(frame)

    def _on_edge_ack(self, _sender, data):
        """Queue one acknowledgement notified by the edge-learning service."""
        code = bytes(data)[0]
        print(f"{self.stamp()} edge ack 0x{code:02X}")
        self.edge_acks.put_nowait(code)

    async def connect(self):
        """Connect and subscribe to both notification characteristics."""
        await self.client.connect()
        await self.client.start_notify(NUS_TX_CHAR_UUID, self._on_nus)
        await self.client.start_notify(EDGE_ACK_CHAR_UUID, self._on_edge_ack)
        print(f"{self.stamp()} connected, mtu {self.client.mtu_size}")

    async def disconnect(self):
        """Drop the link if it is still up."""
        if self.client.is_connected:
            await self.client.disconnect()

    async def send_nus_command(self, command, payload=""):
        """Send one command frame in the phone's `<ft>,<idx>,<len>,<cmd>:` format."""
        frame = f"1,0,0,{command}:{payload}\r".encode()
        print(f"{self.stamp()} -> NUS command {command}:{payload}")
        await self.client.write_gatt_char(NUS_RX_CHAR_UUID, frame, response=False)

    def forget_nus_frames(self):
        """Drop the NUS frames received so far."""
        while not self.nus_frames.empty():
            self.nus_frames.get_nowait()

    async def wait_nus_frame(self, matches, timeout):
        """Return the first queued NUS frame accepted by `matches`, or None."""
        deadline = time.monotonic() + timeout
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return None
            try:
                frame = await asyncio.wait_for(self.nus_frames.get(), remaining)
            except asyncio.TimeoutError:
                return None
            if matches(frame):
                return frame

    async def expect_command_ack(self, command, timeout=ANSWER_TIMEOUT_S):
        """Return True once the board acknowledges `command` with ACK_DONE."""
        expected = f"{command}:{ACK_DONE}"
        frame = await self.wait_nus_frame(lambda f: expected in f, timeout)
        return frame is not None

    async def write_edge_command(self, value):
        """Write one edge-learning command with response; return the seconds it took.

        Returns None when the write did not complete within WRITE_TIMEOUT_S, which
        is how a handler that blocks the BT RX thread shows up from here.
        """
        print(f"{self.stamp()} -> edge command {value}")
        began = time.monotonic()
        try:
            await asyncio.wait_for(
                self.client.write_gatt_char(
                    EDGE_CMD_CHAR_UUID, bytes([value]), response=True
                ),
                WRITE_TIMEOUT_S,
            )
        except Exception as exc:
            print(f"{self.stamp()} edge command {value} failed: {exc!r}")
            return None
        return time.monotonic() - began

    async def wait_edge_ack(self, code, timeout):
        """Return True once the edge-learning service notifies `code`."""
        deadline = time.monotonic() + timeout
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return False
            try:
                seen = await asyncio.wait_for(self.edge_acks.get(), remaining)
            except asyncio.TimeoutError:
                return False
            if seen == code:
                return True

    async def stays_up_for(self, seconds):
        """Return True if the link is still connected after `seconds`."""
        try:
            await asyncio.wait_for(self.disconnected.wait(), seconds)
        except asyncio.TimeoutError:
            return self.client.is_connected
        return False

    async def answers(self):
        """Return True if the board still serves CMD_APP_INFO to completion."""
        await self.send_nus_command(CMD_APP_INFO)
        frame = await self.wait_nus_frame(
            lambda f: f.startswith(f"{FRAME_MF_LAST},") and f",{CMD_APP_INFO}:" in f,
            ANSWER_TIMEOUT_S,
        )
        return frame is not None


def split_frame(frame):
    """Return (frame type, command, data) of a NUS frame, or None."""
    fields = frame.rstrip("\r").split(",", 3)
    if len(fields) < 4:
        return None
    command, _, data = fields[3].partition(":")
    try:
        return int(fields[0]), int(command), data
    except ValueError:
        return None


def is_state_report_frame(frame):
    """Return True for a frame of a state report, not a label reply."""
    parts = split_frame(frame)
    return (
        parts is not None
        and parts[1] == CMD_KWS_STATE
        and not parts[2].startswith("LABEL:")
    )


def parse_state_report(data):
    """Turn the joined data of a state report into a dict, or None."""
    fields = data.split(",")
    try:
        inference, edge, selected, count = (int(value) for value in fields[:4])
        classes = [
            {"learned": int(fields[i + 1]), "label": fields[i + 2]}
            for i in range(4, 4 + 3 * count, 3)
        ]
    except (ValueError, IndexError):
        print(f"malformed state report {data!r}")
        return None
    return {
        "inference": inference,
        "edge": edge,
        "selected": selected,
        "count": count,
        "classes": classes,
    }


async def request_state(link):
    """Ask for the state report and return it as a dict, or None."""
    link.forget_nus_frames()
    await link.send_nus_command(CMD_KWS_STATE, "GET")
    deadline = time.monotonic() + ANSWER_TIMEOUT_S
    parts = None
    while True:
        frame = await link.wait_nus_frame(
            is_state_report_frame, deadline - time.monotonic()
        )
        if frame is None:
            return None
        frame_type, _, data = split_frame(frame)
        if frame_type in (FRAME_SINGLE, FRAME_MF_START):
            parts = []
        if parts is None:
            continue
        parts.append(data)
        if frame_type in (FRAME_SINGLE, FRAME_MF_LAST):
            return parse_state_report("".join(parts))


async def expect_state(link, label, **expected):
    """Pass when the state report has the values given in `expected`."""
    report = await request_state(link)
    if report is None or any(report[k] != v for k, v in expected.items()):
        print(f"FAIL {label}: state {report}, expected {expected}")
        return False
    print(f"PASS {label}: state {report}")
    return True


async def set_label(link, index, text, expected_reply):
    """Set the label of class `index` and pass when the reply is as expected."""
    link.forget_nus_frames()
    await link.send_nus_command(CMD_KWS_STATE, f"LABEL:{index}:{text}")
    prefix = f"LABEL:{index}:"

    def is_reply(frame):
        parts = split_frame(frame)
        return parts is not None and parts[2].startswith(prefix)

    frame = await link.wait_nus_frame(is_reply, ANSWER_TIMEOUT_S)
    reply = split_frame(frame)[2] if frame else None
    if reply != prefix + expected_reply:
        print(f"FAIL label {text!r}: reply {reply!r}, expected {expected_reply!r}")
        return False
    return True


async def expect_label(link, index, text):
    """Pass when class `index` shows `text`, or its default label for None."""
    report = await request_state(link)
    if report is None or index >= report["count"]:
        print(f"FAIL label: no class {index} in {report}")
        return False
    label = report["classes"][index]["label"]
    passed = label.startswith("cls_") if text is None else label == text
    if not passed:
        print(f"FAIL label: class {index} shows {label!r}, expected {text!r}")
    return passed


async def find_board(device_name, timeout=30.0):
    """Return the first advertised device named `device_name`, or None."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        found = await BleakScanner.discover(timeout=5.0, return_adv=True)
        for device, advertisement in found.values():
            if advertisement.local_name == device_name:
                return device
    return None


async def stays_alive(link, label):
    """Prove the board survived whatever `label` just did to it.

    Passes when the link stays up for longer than the watchdog period and the
    board still answers a command afterwards.
    """
    if not await link.stays_up_for(HOLD_S):
        print(f"FAIL {label}: the link dropped within {HOLD_S:.0f} s")
        return False
    if not await link.answers():
        print(f"FAIL {label}: the board no longer answers CMD_APP_INFO")
        return False
    return True


async def command_and_stay_alive(link, value, label):
    """Write one edge-learning command and prove the board survived it.

    Passes when the write returns promptly and the board is still alive
    afterwards.
    """
    print(f"::group::{label}")
    elapsed = await link.write_edge_command(value)
    if elapsed is None:
        print(f"FAIL {label}: the write did not return")
        print("::endgroup::")
        return False
    print(f"write returned in {elapsed * 1000:.0f} ms")
    passed = await stays_alive(link, label)
    print(("PASS " if passed else "FAIL ") + label)
    print("::endgroup::")
    return passed


async def check_state_report(link):
    """Ask for the state report: an edge learning model has at least one class."""
    report = await request_state(link)
    passed = report is not None and report["count"] > 0
    print(f"{'PASS' if passed else 'FAIL'} state report: {report}")
    return passed


async def check_labels(link):
    """Store a label and read it back, have bad ones refused, then restore it."""
    print("::group::labels")
    passed = (
        await set_label(link, 0, "Hey Tag", "OK")
        and await expect_label(link, 0, "Hey Tag")
        and await set_label(link, 0, "a,b", "ERR:CHARS")
        and await set_label(link, 0, " lead", "ERR:CHARS")
        and await set_label(link, 0, "x" * 17, "ERR:LEN")
        and await set_label(link, 99, "x", "ERR:INDEX")
        and await set_label(link, 0, "", "OK")
        and await expect_label(link, 0, None)
    )
    print(("PASS" if passed else "FAIL") + " labels")
    print("::endgroup::")
    return passed


async def check_toggle_while_stopped(link):
    """Stop the application and toggle: edge learning starts from the stopped state."""
    await link.send_nus_command(CMD_DEPLOY_STOP)
    if not await link.expect_command_ack(CMD_DEPLOY_STOP):
        print("FAIL: CMD_DEPLOY_STOP was not acknowledged")
        return False
    if not await command_and_stay_alive(link, EDGE_TOGGLE, "toggle while stopped"):
        return False
    return await expect_state(link, "toggle while stopped", inference=0, edge=1)


async def check_toggle_cycles(link, cycles):
    """Start the application and toggle learn select on and off `cycles` times.

    Starting the application ends the edge learning the previous phase began.
    """
    await link.send_nus_command(CMD_DEPLOY_START)
    if not await link.expect_command_ack(CMD_DEPLOY_START):
        print("FAIL: CMD_DEPLOY_START was not acknowledged")
        return False
    if not await expect_state(link, "start ends edge learning", inference=1, edge=0):
        return False
    for cycle in range(1, cycles + 1):
        on_label = f"cycle {cycle}: toggle on"
        if not await command_and_stay_alive(link, EDGE_TOGGLE, on_label):
            return False
        off_label = f"cycle {cycle}: toggle off"
        if not await command_and_stay_alive(link, EDGE_TOGGLE, off_label):
            return False
    return True


async def check_toggle_burst(link, count):
    """Toggle `count` times half a second apart, then prove the board survived.

    An even count lands the state machine back in inference, so the phase after
    this one starts from the same place as a fresh boot.
    """
    print("::group::toggle burst")
    for _ in range(count):
        if await link.write_edge_command(EDGE_TOGGLE) is None:
            print("FAIL toggle burst: a write did not return")
            print("::endgroup::")
            return False
        await asyncio.sleep(0.5)
    passed = await stays_alive(link, "toggle burst")
    print(("PASS" if passed else "FAIL") + " toggle burst")
    print("::endgroup::")
    return passed


async def check_learning_session(link):
    """Enter a learning session, stay in it, and leave it, alive throughout.

    The learning-started acknowledgement is the board's own confirmation that the
    state machine reached learning mode. The session is left through learn select
    and a reset of the learned classes, then the toggle back to inference.
    """
    if not await command_and_stay_alive(link, EDGE_TOGGLE, "session: toggle on"):
        return False
    print("::group::session: start learning")
    if await link.write_edge_command(EDGE_START_LEARNING) is None:
        print("FAIL session: the start-learning write did not return")
        print("::endgroup::")
        return False
    if not await link.wait_edge_ack(ACK_LEARNING_START, 6.0):
        print("FAIL session: no learning-started acknowledgement")
        print("::endgroup::")
        return False
    passed = await stays_alive(link, "session: in learning mode")
    passed = passed and await expect_state(link, "session: learning", edge=2)
    print(("PASS" if passed else "FAIL") + " session: start learning")
    print("::endgroup::")
    if not passed:
        return False
    leave = (
        (EDGE_NEXT_CLASS, "session: back to learn select"),
        (EDGE_RESET_LEARNED, "session: reset learned classes"),
        (EDGE_TOGGLE, "session: toggle off"),
    )
    for value, label in leave:
        if not await command_and_stay_alive(link, value, label):
            return False
    return await expect_state(link, "session: inference resumed", inference=1, edge=0)


async def check_stop_ends_edge_learning(link):
    """Toggle edge learning on, then stop the application: both end together."""
    if not await command_and_stay_alive(link, EDGE_TOGGLE, "stop: toggle on"):
        return False
    await link.send_nus_command(CMD_DEPLOY_STOP)
    if not await link.expect_command_ack(CMD_DEPLOY_STOP):
        print("FAIL: CMD_DEPLOY_STOP was not acknowledged")
        return False
    return await expect_state(link, "stop ends edge learning", inference=0, edge=0)


def unpack_package(path, into):
    """Unpack a model package the phone installs.

    Args:
        path: The .zip, holding info.yaml and the two program files.
        into: Directory to unpack it into.

    Returns:
        (metadata, info_path, data_path), the metadata read from info.yaml.
    """
    with zipfile.ZipFile(path) as package:
        package.extractall(into)
    info_yaml = next(Path(into).rglob("info.yaml"))
    info_path = next(info_yaml.parent.glob("*_program_info.bin"))
    data_path = next(info_yaml.parent.glob("*_program_data.bin"))
    with open(info_yaml) as fh:
        metadata = yaml.safe_load(fh)
    return metadata, info_path, data_path


class _OpenClient:
    """Hand the open link to send_file, which expects to connect by itself."""

    def __init__(self, client):
        self._client = client

    async def __aenter__(self):
        return self._client

    async def __aexit__(self, *exc):
        return False


async def install_package(link, package, label):
    """Install a model package over the open link and prove the board survived.

    Passes when the board confirms the model installed and running, and then
    stays connected for longer than the watchdog period.
    """
    metadata, info_path, data_path = package
    edge = metadata.get("edge_learning") or {}
    prefix = info_path.name.replace("_program_info.bin", "")
    print(f"::group::{label}")
    ref.BleakClient = lambda _address, **_kwargs: _OpenClient(link.client)
    try:
        installed = await ref.send_file(
            link.client.address,
            str(data_path),
            str(info_path),
            input_shape=metadata["input_shape"],
            output_shape=metadata["output_shape"],
            flash_address=int(str(metadata["flash_address"]), 0),
            is_edge_learned=bool(edge.get("enabled")),
            num_edge_classes=((int(edge.get("num_neurons") or 1) & 0xFFFF) << 16)
            | (int(edge.get("num_el_classes") or 0) & 0xFFFF),
            fs_name=f"/model_meta/{prefix}",
            model_name=metadata.get("app", ""),
            mfcc_fs=metadata.get("mfcc_fs", 0.0),
            silence_class=metadata.get("silence_class", 0),
            unknown_class=metadata.get("unknown_class", 0),
            inference_mode=1 if str(metadata.get("inference_mode")) == "async" else 0,
        )
    except Exception as exc:
        print(f"{link.stamp()} install failed: {exc!r}")
        installed = False
    finally:
        try:
            await link.client.stop_notify(ref.STATUS_CHAR_UUID)
        except Exception:
            pass
    passed = installed and await stays_alive(link, label)
    print(("PASS " if passed else "FAIL ") + label)
    print("::endgroup::")
    return passed


async def learn_first_class(link):
    """Label class 0 and learn it, with a keyword said at the board.

    Ends in class selection, as a completed learning session does.
    """
    if not await set_label(link, 0, LEARNED_LABEL, "OK"):
        return False
    if not await command_and_stay_alive(link, EDGE_TOGGLE, "installs: toggle on"):
        return False
    if await link.write_edge_command(EDGE_START_LEARNING) is None:
        print("FAIL installs: the start-learning write did not return")
        return False
    if not await link.wait_edge_ack(ACK_LEARNING_START, 6.0):
        print("FAIL installs: no learning-started acknowledgement")
        return False
    print(f"::notice::Say one keyword {LEARN_UTTERANCES} times at the board now")
    if not await link.wait_edge_ack(ACK_LEARNING_DONE, LEARN_TIMEOUT_S):
        print("FAIL installs: learning did not complete; was the keyword said?")
        await link.write_edge_command(EDGE_NEXT_CLASS)
        return False
    return await expect_learned_class(link, "installs: class 0 learned")


async def expect_learned_class(link, label, **expected):
    """Pass when class 0 is learned under LEARNED_LABEL and `expected` holds."""
    report = await request_state(link)
    first = report["classes"][0] if report and report["count"] else None
    passed = first == {"learned": 1, "label": LEARNED_LABEL} and all(
        report[k] == v for k, v in expected.items()
    )
    print(f"{'PASS' if passed else 'FAIL'} {label}: state {report}")
    return passed


async def check_installs_around_edge_learning(link, plain_package, el_package):
    """Install plain, edge learning, learn a class, plain during it, edge learning.

    After every install edge learning is off, inference runs as it did before
    edge learning, and the report has the class count of the model installed.
    The class learned before the plain install comes back with the edge
    learning model. The learned classes are reset at the end.
    """
    count = int(el_package[0]["edge_learning"]["num_el_classes"])
    await link.send_nus_command(CMD_DEPLOY_START)
    if not await link.expect_command_ack(CMD_DEPLOY_START):
        print("FAIL: CMD_DEPLOY_START was not acknowledged")
        return False
    return (
        await install_package(link, plain_package, "installs: plain")
        and await expect_state(link, "installs: plain", inference=1, edge=0, count=0)
        and await install_package(link, el_package, "installs: edge learning")
        and await expect_state(
            link, "installs: edge learning", inference=1, edge=0, count=count
        )
        and await learn_first_class(link)
        and await install_package(
            link, plain_package, "installs: plain during edge learning"
        )
        and await expect_state(
            link, "installs: plain ends edge learning", inference=1, edge=0, count=0
        )
        and await install_package(link, el_package, "installs: edge learning again")
        and await expect_learned_class(
            link, "installs: learned class kept", inference=1, edge=0, count=count
        )
        and await command_and_stay_alive(link, EDGE_TOGGLE, "installs: toggle on")
        and await command_and_stay_alive(link, EDGE_RESET_LEARNED, "installs: reset")
        and await command_and_stay_alive(link, EDGE_TOGGLE, "installs: toggle off")
    )


async def run(args):
    """Run every phase against the board and return the per-phase results."""
    device = await find_board(args.device_name)
    if device is None:
        print(f"Error: no device named {args.device_name!r} is advertising")
        return None
    link = BoardLink(device)
    results = {}
    try:
        await link.connect()
        results["state report"] = await check_state_report(link)
        results["labels"] = await check_labels(link)
        results["toggle while stopped"] = await check_toggle_while_stopped(link)
        results["toggle cycles"] = await check_toggle_cycles(link, args.cycles)
        results["toggle burst"] = await check_toggle_burst(link, args.burst)
        results["learning session"] = await check_learning_session(link)
        results["stop ends edge learning"] = await check_stop_ends_edge_learning(link)
        if args.plain_package:
            with tempfile.TemporaryDirectory() as unpacked:
                plain_package = unpack_package(args.plain_package, Path(unpacked, "p"))
                el_package = unpack_package(args.el_package, Path(unpacked, "el"))
                results[
                    "installs around edge learning"
                ] = await check_installs_around_edge_learning(
                    link, plain_package, el_package
                )
    finally:
        await link.disconnect()
    return results


def main():
    """Parse the command line, run the test, and print the summary."""
    parser = argparse.ArgumentParser(
        description="Edge-learning BLE HIL regression test"
    )
    parser.add_argument(
        "--device-name", default=None, help="default: from the last build's Kconfig"
    )
    parser.add_argument(
        "--cycles", type=int, default=3, help="learn-select on/off cycles to run"
    )
    parser.add_argument(
        "--burst", type=int, default=10, help="rapid toggles to send back to back"
    )
    parser.add_argument(
        "--plain-package", help="plain keyword spotting model .zip, for the installs"
    )
    parser.add_argument(
        "--el-package", help="edge-learning model .zip, for the installs"
    )
    args = parser.parse_args()
    if bool(args.plain_package) != bool(args.el_package):
        parser.error("--plain-package and --el-package go together")

    args.device_name = args.device_name or ref.get_device_name()
    if not args.device_name:
        print("Error: could not determine the BLE device name")
        return 1

    results = asyncio.run(run(args))
    if results is None:
        return 1

    print("\n===== SUMMARY =====")
    for name, passed in results.items():
        print(f"{'PASS' if passed else 'FAIL'}  {name}")
    return 0 if all(results.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
