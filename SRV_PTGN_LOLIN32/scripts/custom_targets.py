"""
Custom PlatformIO targets pentru SRV_PTGN_LOLIN32
--------------------------------------------------
  pio run -t erase_nvs      → sterge doar partitia NVS
  pio run -t fresh_upload   → erase NVS + upload firmware + upload LittleFS
"""
# pyright: reportUndefinedVariable=false

Import("env")

# Offset-uri din partitions_ota_spiffs.csv
NVS_OFFSET = "0x9000"
NVS_SIZE   = "0x5000"


def _esptool_erase_nvs(env):
    """Ruleaza esptool prin Python (cross-platform, inclusiv Windows)."""
    import subprocess, sys, os

    # Calea catre esptool din pachetele PlatformIO (get_package_dir gestioneaza sufixul de versiune)
    esptool = os.path.join(
        env.PioPlatform().get_package_dir("tool-esptoolpy"),
        "esptool.py"
    )

    port  = env.subst("$UPLOAD_PORT")
    baud  = env.subst("$UPLOAD_SPEED")

    cmd = [
        sys.executable,   # python.exe / python3 — cel folosit de PlatformIO
        esptool,
        "--chip",  "esp32",
        "--port",  port,
        "--baud",  baud,
        "erase_region", NVS_OFFSET, NVS_SIZE,
    ]

    print(f"\n>>> Stergere NVS: port={port} offset={NVS_OFFSET} size={NVS_SIZE} <<<")
    print("CMD:", " ".join(cmd), "\n")

    result = subprocess.run(cmd)
    if result.returncode != 0:
        print("\nEROARE: erase_region a esuat.")
        env.Exit(1)

    print("\n>>> NVS sters cu succes. <<<\n")


# ── Target: erase_nvs ────────────────────────────────────────────────────────
def do_erase_nvs(source, target, env):
    _esptool_erase_nvs(env)

env.AddCustomTarget(
    name         = "erase_nvs",
    dependencies = None,
    actions      = do_erase_nvs,
    title        = "Erase NVS",
    description  = "Sterge partitia NVS (WiFi credentials, Preferences). LittleFS intact.",
)


# ── Target: fresh_upload ─────────────────────────────────────────────────────
def do_fresh_upload(source, target, env):
    import subprocess, sys

    project_dir = env.subst("$PROJECT_DIR")
    pio_env     = env["PIOENV"]

    # 1. Erase NVS
    _esptool_erase_nvs(env)

    # 2. Upload firmware
    print("\n>>> Upload firmware <<<\n")
    result = subprocess.run(
        [sys.executable, "-m", "platformio", "run", "-t", "upload", "-e", pio_env],
        cwd=project_dir,
    )
    if result.returncode != 0:
        print("\nEROARE: upload firmware a esuat.")
        env.Exit(1)

    # 3. Upload LittleFS
    print("\n>>> Upload LittleFS <<<\n")
    result = subprocess.run(
        [sys.executable, "-m", "platformio", "run", "-t", "uploadfs", "-e", pio_env],
        cwd=project_dir,
    )
    if result.returncode != 0:
        print("\nEROARE: upload LittleFS a esuat.")
        env.Exit(1)

    print("\n>>> fresh_upload complet. La boot: portal captiv WiFi activ. <<<\n")

env.AddCustomTarget(
    name         = "fresh_upload",
    dependencies = None,
    actions      = do_fresh_upload,
    title        = "Fresh Upload (erase NVS + firmware + LittleFS)",
    description  = "Erase NVS, upload firmware si LittleFS. Portalul captiv WiFi va fi activ la boot.",
)
