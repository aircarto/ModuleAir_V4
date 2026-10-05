"""
OTA Upload Script for ModuleAir
Uploads firmware.bin to the OTA server after a successful build.

Usage:
  Manual:     python ota_upload.py -d ModuleAir -v 0.0.1 -k YOUR_API_KEY
  PlatformIO: add "extra_scripts = post:ota_upload.py" to platformio.ini
              and configure ota_config.ini
"""

import sys
import os
import configparser
import argparse

# Detect if running as PlatformIO post-script or standalone
is_pio = "Import" in dir() if False else False
try:
    Import("env")
    is_pio = True
except:
    is_pio = False

# Build classique (AirCarto) par défaut pour l'OTA.
# Pour pousser la build atmosud : passer -f .pio/build/atmosud/firmware.bin
FIRMWARE_PATH = os.path.join(".pio", "build", "moduleair", "firmware.bin")
CONFIG_FILE = "ota_config.ini"
DEFAULT_SERVER = "https://gestion.aircarto.fr/api"
DEFAULT_DEVICE = "ModuleAir"


def get_version_from_config_h():
    """Extract FIRMWARE_VERSION from src/config.h"""
    config_h = os.path.join("src", "config.h")
    if os.path.exists(config_h):
        with open(config_h, "r") as f:
            for line in f:
                if '#define FIRMWARE_VERSION' in line:
                    return line.split('"')[1]
    return None


# Garde-fou AtmoSud : un binaire publie en OTA peut etre installe par n'importe
# quel capteur de la flotte, y compris les cartes stampees AtmoSud. Compile sans
# secrets.ini, il ne contient pas l'envoi MicroSpot (compile-out silencieux) :
# chaque capteur AtmoSud qui s'y met a jour cesserait d'alimenter uSpot.
# Ce message de log n'existe dans le binaire que si ATMOSUD_SERVER_URL a ete
# injecte (data_sender.cpp, bloc #ifdef) — marqueur sans rien de secret.
ATMOSUD_MARKER = b"[AtmoSud] POST"


def upload_flags(version, device):
    data = {"version": version, "device": device}
    if os.environ.get("OTA_FORCE_VERSION"):
        print("[OTA] ATTENTION : OTA_FORCE_VERSION defini -> version publiee meme si elle n'est pas plus recente")
        data["force_version"] = "1"
    if os.environ.get("OTA_ALLOW_NO_ATMOSUD"):
        data["allow_no_atmosud"] = "1"
    return data


def check_atmosud_compiled_in(firmware_path):
    """Refuse la publication d'un firmware sans envoi AtmoSud (OTA_ALLOW_NO_ATMOSUD=1 pour forcer)."""
    with open(firmware_path, "rb") as f:
        if ATMOSUD_MARKER in f.read():
            print("[OTA] Garde-fou AtmoSud : envoi MicroSpot present dans le binaire")
            return
    if os.environ.get("OTA_ALLOW_NO_ATMOSUD"):
        print("[OTA] ATTENTION : firmware SANS envoi AtmoSud publie (OTA_ALLOW_NO_ATMOSUD defini)")
        return
    print("[OTA] REFUS : ce firmware a ete compile sans secrets.ini (envoi AtmoSud absent).")
    print("[OTA]   Le publier couperait uSpot sur tous les capteurs AtmoSud qui se mettent a jour.")
    print("[OTA]   Ajoutez secrets.ini a la racine du projet (cf. secrets.example.ini), puis recompilez.")
    print("[OTA]   Publication volontaire sans AtmoSud : OTA_ALLOW_NO_ATMOSUD=1")
    sys.exit(1)


def upload_firmware(server, api_key, device, version, firmware_path):
    """Envoie le firmware ; le serveur refuse (HTTP 409) une version non plus
    récente que la publiée (git pull oublié ?) et, pour ModuleAir, un binaire
    sans envoi AtmoSud. Forçage explicite : OTA_FORCE_VERSION=1."""
    """Upload firmware to OTA server"""
    import requests

    url = f"{server}/ota/{device}/upload"

    print(f"[OTA] Uploading firmware v{version} for {device} to {url}")
    print(f"[OTA] File: {firmware_path} ({os.path.getsize(firmware_path)} bytes)")

    headers = {"X-OTA-Key": api_key}

    with open(firmware_path, "rb") as f:
        response = requests.post(
            url,
            files={"firmware": ("firmware.bin", f, "application/octet-stream")},
            data=upload_flags(version, device),
            headers=headers,
        )

    if response.status_code == 200:
        print(f"[OTA] Upload successful! Server response: {response.text}")
        return True
    else:
        print(f"[OTA] Upload failed! HTTP {response.status_code}: {response.text}")
        return False


def main(firmware_override=None):
    # Determine config source
    config = configparser.ConfigParser()
    server = DEFAULT_SERVER
    api_key = None
    device = None
    version = None

    # Try ota_config.ini first
    if os.path.exists(CONFIG_FILE):
        config.read(CONFIG_FILE)
        server = config.get("ota", "server", fallback=DEFAULT_SERVER)
        api_key = config.get("ota", "api_key", fallback=None)
        device = config.get("ota", "device", fallback=DEFAULT_DEVICE)
        version = config.get("ota", "version", fallback=None)

    # CLI arguments override config file
    parser = argparse.ArgumentParser(description="Upload OTA firmware")
    parser.add_argument("-d", "--device", help="Device type (e.g. ModuleAir)")
    parser.add_argument("-v", "--version", help="Firmware version")
    parser.add_argument("-k", "--key", help="API key")
    parser.add_argument("-s", "--server", help="Server URL")
    parser.add_argument("-f", "--firmware", help="Firmware binary path", default=FIRMWARE_PATH)

    args, _ = parser.parse_known_args()

    if args.device:
        device = args.device
    if args.version:
        version = args.version
    if args.key:
        api_key = args.key
    if args.server:
        server = args.server

    # Auto-detect version from config.h if not specified
    if not version:
        version = get_version_from_config_h()
        if version:
            print(f"[OTA] Auto-detected version from config.h: {version}")

    # Default device
    if not device:
        device = DEFAULT_DEVICE

    # When called from the PlatformIO post-build hook we pass the path of the
    # firmware that was actually built for THIS env (.pio/build/<env>/firmware.bin).
    # It takes priority over the hardcoded default so building moduleair_en /
    # atmosud / atmosud_en uploads the right binary, not always the moduleair one.
    firmware_path = firmware_override if firmware_override else args.firmware

    # Validate
    if not api_key:
        print("[OTA] Error: API key required. Use -k flag or set api_key in ota_config.ini")
        sys.exit(1)
    if not version:
        print("[OTA] Error: Version required. Use -v flag or set version in ota_config.ini")
        sys.exit(1)
    if not os.path.exists(firmware_path):
        print(f"[OTA] Error: Firmware not found at {firmware_path}")
        sys.exit(1)

    check_atmosud_compiled_in(firmware_path)

    if not upload_firmware(server, api_key, device, version, firmware_path):
        # Build en echec visible : un refus du serveur ne doit pas passer pour un SUCCESS
        sys.exit(1)


# PlatformIO post-build hook
if is_pio:
    def ota_post_build(source, target, env):
        # OTA_SKIP=1 pio run ... -> build sans pousser sur le serveur OTA
        # (meme garde que le ota_upload.py de NebuleAir). Indispensable pour
        # les builds de verification locale.
        if os.environ.get("OTA_SKIP"):
            print("[OTA] OTA_SKIP defini -> upload saute pour ce build")
            return
        # target[0] is .pio/build/<current-env>/firmware.bin — upload exactly
        # the binary that was just built, whichever env it is.
        main(str(target[0]))

    env.AddPostAction("$BUILD_DIR/firmware.bin", ota_post_build)
else:
    if __name__ == "__main__":
        main()
