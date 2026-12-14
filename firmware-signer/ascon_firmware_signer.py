import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path


SIGNED_FILENAME = "signed_firmware.bin"
ASCON_KEY = "000102030405060708090a0b0c0d0e0f"
ASCON_TAG_SIZE = 16
BOOTLOADER_SIZE = 0x2000
FW_INFO_OFFSET = 0x150
FW_SIGN_OFFSET = FW_INFO_OFFSET + ASCON_TAG_SIZE
FW_INFO_VERSION_OFFSET = 8
FW_INFO_LENGTH_OFFSET = 12

SIGNER_DIR = Path(__file__).resolve().parent
PROJECT_DIR = SIGNER_DIR.parent
ASCON_INCLUDE_DIR = PROJECT_DIR / "include" / "ascon"
ASCON_SOURCE = PROJECT_DIR / "src" / "ascon" / "prf.c"
MAC_WRAPPER_SOURCE = SIGNER_DIR / "ascon_mac_file.c"


def calculate_ascon_mac(message):
    with tempfile.TemporaryDirectory(prefix="ascon-mac-") as temp_dir:
        executable = Path(temp_dir) / (
            "ascon_mac_file.exe" if os.name == "nt" else "ascon_mac_file"
        )
        subprocess.run(
            [
                "gcc",
                "-std=c99",
                "-O2",
                "-I",
                str(ASCON_INCLUDE_DIR),
                str(MAC_WRAPPER_SOURCE),
                str(ASCON_SOURCE),
                "-o",
                str(executable),
            ],
            check=True,
        )
        result = subprocess.check_output(
            [str(executable), ASCON_KEY, str(len(message))],
            input=message,
        )
        return bytes.fromhex(result.decode().strip())


def main():
    if len(sys.argv) != 3:
        print("Usage: ascon_firmware_signer.py <input file> <version in hex>")
        return 1

    with open(sys.argv[1], "rb") as firmware_file:
        firmware_file.seek(BOOTLOADER_SIZE)
        firmware_image = bytearray(firmware_file.read())

    version = int(sys.argv[2], 16)
    struct.pack_into(
        "<I", firmware_image, FW_INFO_OFFSET + FW_INFO_VERSION_OFFSET, version
    )
    struct.pack_into(
        "<I", firmware_image, FW_INFO_OFFSET + FW_INFO_LENGTH_OFFSET, len(firmware_image)
    )

    mac_message = firmware_image[:FW_SIGN_OFFSET] + firmware_image[
        FW_SIGN_OFFSET + ASCON_TAG_SIZE :
    ]
    signature = calculate_ascon_mac(mac_message)

    print(f"Firmware Version {version}")
    print(f"Key = {ASCON_KEY}")
    print(f"Signature = {signature.hex()}")

    firmware_image[FW_SIGN_OFFSET : FW_SIGN_OFFSET + ASCON_TAG_SIZE] = signature
    with open(SIGNED_FILENAME, "wb") as signed_file:
        signed_file.write(firmware_image)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
