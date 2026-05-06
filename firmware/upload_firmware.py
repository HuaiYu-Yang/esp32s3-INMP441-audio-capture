import subprocess
import sys
from pathlib import Path

from serial.tools import list_ports


def score_port(port):
    device = (port.device or "").upper()
    desc = (port.description or "").lower()
    hwid = (port.hwid or "").lower()
    score = 0
    if "usb" in desc or "usb" in hwid:
        score += 100
    if device != "COM1":
        score += 10
    if any(token in desc for token in ("cp210", "ch340", "ch910", "ftdi", "usb serial", "uart")):
        score += 20
    return score


def detect_upload_port():
    ports = list(list_ports.comports())
    if not ports:
        return None
    ports.sort(key=score_port, reverse=True)
    for port in ports:
        if (port.device or "").upper() != "COM1":
            return port.device
    return None


def find_boot_app0():
    packages_dir = Path.home() / ".platformio" / "packages"
    matches = sorted(packages_dir.glob("framework-arduinoespressif32*/tools/partitions/boot_app0.bin"))
    return matches[0] if matches else None


def main():
    if len(sys.argv) != 3:
        print("Usage: upload_firmware.py <baud> <firmware.bin>", file=sys.stderr)
        return 2

    baud = sys.argv[1]
    firmware = Path(sys.argv[2]).resolve()
    build_dir = firmware.parent
    bootloader = build_dir / "bootloader.bin"
    partitions = build_dir / "partitions.bin"
    boot_app0 = find_boot_app0()
    upload_port = detect_upload_port()

    if not upload_port:
        print("Auto-detected upload port: none", file=sys.stderr)
        print("No suitable serial upload port found. Connect the ESP32-S3 and try again.", file=sys.stderr)
        return 2

    required_images = [bootloader, partitions, firmware]
    if boot_app0 is not None:
        required_images.append(boot_app0)
    missing = [str(path) for path in required_images if not path.exists()]
    if missing:
        print("Missing flash image(s):", file=sys.stderr)
        for path in missing:
            print(f"  {path}", file=sys.stderr)
        return 2
    if boot_app0 is None:
        print("Could not locate boot_app0.bin in PlatformIO packages.", file=sys.stderr)
        return 2

    print(f"Auto-detected upload port: {upload_port}")

    esptool_py = Path.home() / ".platformio" / "tools" / "tool-esptoolpy" / "esptool.py"
    erase_cmd = [
        sys.executable,
        str(esptool_py),
        "--chip",
        "esp32s3",
        "--port",
        upload_port,
        "--baud",
        baud,
        "--before",
        "default-reset",
        "--after",
        "no-reset",
        "erase-flash",
    ]
    write_cmd = [
        sys.executable,
        str(esptool_py),
        "--chip",
        "esp32s3",
        "--port",
        upload_port,
        "--baud",
        baud,
        "--before",
        "default-reset",
        "--after",
        "hard-reset",
        "write-flash",
        "-z",
        "--flash-mode",
        "qio",
        "--flash-freq",
        "80m",
        "--flash-size",
        "detect",
        "0x0",
        str(bootloader),
        "0x8000",
        str(partitions),
        "0xe000",
        str(boot_app0),
        "0x10000",
        str(firmware),
    ]
    if subprocess.call(erase_cmd) != 0:
        return 1
    return subprocess.call(write_cmd)


if __name__ == "__main__":
    raise SystemExit(main())
