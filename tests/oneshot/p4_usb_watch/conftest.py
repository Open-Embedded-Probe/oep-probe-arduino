"""The upload goes over the probe's DFU interface (dfu_resume.py): its HS port has no boot ROM behind it."""
import os
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
import dfu_resume  # noqa: E402
from probe_upload import dfu_interface  # noqa: E402


def pytest_arduino_cli_upload(build_path):
    unit = os.environ["OEP_USB_WATCH_UNIT_ID"]
    image, = Path(build_path).glob("*.ino.bin")
    dfu_resume.main(["--serial", unit, "--intf", str(dfu_interface(unit)), str(image)])
    return True
