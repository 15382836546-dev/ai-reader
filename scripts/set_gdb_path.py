import os

Import("env")


def _find_esp_idf_gdb(cc_path):
    """Point PlatformIO's GDB client to the standalone ESP-IDF gdb package.

    The pioarduino/espressif32 platform expects separate
    `tool-riscv32-esp-elf-gdb` / `tool-xtensa-esp-elf-gdb` packages that are
    normally downloaded from the pioarduino registry. On this machine the
    ESP-IDF installer already placed matching gdb binaries under
    `~/.espressif/tools/`, so we reuse them instead of fetching new ones.
    """
    home = os.path.expanduser("~")
    cc = os.path.basename(cc_path or "")

    if "riscv32-esp" in cc:
        return os.path.join(
            home,
            ".espressif",
            "tools",
            "riscv32-esp-elf-gdb",
            "17.1_20260402",
            "riscv32-esp-elf-gdb",
            "bin",
            "riscv32-esp-elf-gdb",
        )

    if "xtensa" in cc:
        # Default to the ESP32-S3 binary; it also covers ESP32 generic
        # debugging when the unified xtensa-esp-elf-gdb is used.
        return os.path.join(
            home,
            ".espressif",
            "tools",
            "xtensa-esp-elf-gdb",
            "17.1_20260402",
            "xtensa-esp-elf-gdb",
            "bin",
            "xtensa-esp32s3-elf-gdb",
        )

    return None


gdb_path = _find_esp_idf_gdb(env.subst("$CC"))
if gdb_path and os.path.isfile(gdb_path):
    env.Replace(GDB=gdb_path)
    print("[set_gdb_path] GDB set to: %s" % gdb_path)
else:
    print(
        "[set_gdb_path] Warning: could not locate ESP-IDF GDB for CC=%s, "
        "leaving platform default: %s" % (env.subst("$CC"), env.subst("$GDB"))
    )
