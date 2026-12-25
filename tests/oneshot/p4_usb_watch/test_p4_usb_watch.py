"""The ESP32-P4 / P4X firmware's watch over its own USB device (OepUsbWatch.h, Esp32P4.h watchUsb): stopped in each
way the watch looks for, the probe resets by itself, is back on the bus and says in its firmware text which it was; a
probe left alone, used and streamed from does not reset. Any P4 / P4X probe on its HS port, nothing wired. This
folder's sketch is the released firmware with an interface that stops the USB device; the released firmware has to be
put back afterwards. A one-shot test (tests/oneshot, not collected by default):

  cd tests && OEP_USB_WATCH_UNIT_ID=<unit> uv run pytest oneshot/p4_usb_watch --profile esp32p4 --port <its serial port>
"""
import os
import re
import time

import pytest
import usb.core
from oep_client import call, core, link, registry
from probe_upload import usb_identity

UNIT = os.environ.get("OEP_USB_WATCH_UNIT_ID", "")
ADDRESS = f"oep://{UNIT}"
FIRMWARE = registry.CORE.tlv["describe"]["firmware"]
FAULT = "io.github.open-embedded-probe.usb-fault"
# the watch's longest time (kNoAddressMs), the reset with its core dump, the boot, the host's enumeration
BACK_S = 60


def _open(seconds):
    deadline = time.monotonic() + seconds
    while True:
        try:
            h = link.open_host(ADDRESS)
            core.confirm(h)
            return h
        except Exception:
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.5)


def _state(h):
    return h.limits["boot_id"], dict(reversed(core.describe(h)))[FIRMWARE].decode()


def _use(h, seconds):
    """Requests back to back: a stream of answers on the bulk endpoints."""
    end = time.monotonic() + seconds
    n = 0
    while time.monotonic() < end:
        core.describe(h)
        n += 1
    return n


@pytest.fixture(scope="module", autouse=True)
def settled():
    _open(BACK_S).link.close()


def test_a_busy_and_an_idle_probe_stay_up():
    h = _open(BACK_S)
    before = _state(h)
    assert _use(h, 20) > 100
    h.link.close()
    time.sleep(20)
    h = _open(5)
    assert _state(h)[0] == before[0], f"the probe restarted: {_state(h)[1]}"
    h.link.close()


@pytest.mark.parametrize("what, note", [
    (1, r"crash at \d+ s: usb irq( [0-9a-f]{8}){4}"),
    (2, r"crash at \d+ s: usb task \d+( [0-9a-f]{8})+"),
    (3, r"crash at \d+ s: usb ep0( [0-9a-f]{8}){4}"),
], ids=["interrupt", "task", "endpoint0"])
def test_a_stopped_usb_device_comes_back(what, note):
    h = _open(BACK_S)
    boot, _ = _state(h)
    place = usb_identity(UNIT)   # found by its place: once stopped, it does not answer its serial number
    core.take(h, 10_000, owner="oep-probe-arduino usb_watch")
    call.call(h, FAULT, "stop", what=what)
    h.link.close()
    time.sleep(1)
    if what == 3:   # the host resets the bus and tries to address it again, as an operating system does by itself
        dev = usb.core.find(custom_match=lambda d: (d.bus, list(d.port_numbers or [])) == (place["bus"], place["ports"]))
        try:
            dev.reset()
        except usb.core.USBError:
            pass   # it does not come back from it by itself
    h = _open(BACK_S)
    after, text = _state(h)
    h.link.close()
    print(text)
    assert after != boot
    assert re.search(note, text), text
