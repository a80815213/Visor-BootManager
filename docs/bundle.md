# Single-file EFI and the complete bundle

Visor can be distributed in two forms that both work out of the box:

1. **One self-contained EFI file** — `visor_x64.efi` already contains the
   default configuration, logo, default background, all icons and all EfiFs
   x86_64 filesystem drivers. Copy it to `\EFI\visor\visor_x64.efi` (or
   `\EFI\BOOT\BOOTX64.EFI`) and it boots with the full menu look and
   filesystem support; nothing else has to be copied.
2. **Complete bundle** — `visor-x64-full.zip` mirrors the ESP layout:

   ```
   EFI/BOOT/BOOTX64.EFI
   EFI/visor/visor_x64.efi
   EFI/visor/boot.conf
   EFI/visor/boot.conf.schema.json
   EFI/visor/logo.png
   EFI/visor/backgrounds/*.png      (all six wallpapers)
   EFI/visor/icons/*.png
   EFI/visor/drivers/*.efi          (all EfiFs x86_64 drivers)
   README.txt
   ```

   Extract the archive at the root of the ESP to install everything, or use
   it as a portable "Visor folder" to carry between machines.

## What is embedded and when it is used

| Resource | Embedded path | Fallback behaviour |
| --- | --- | --- |
| Default config | `\EFI\visor\boot.conf` | Used when no `boot.conf` exists on any volume; entries are still auto-detected. |
| Schema | `\EFI\visor\boot.conf.schema.json` | Shipped for editors; not read at boot. |
| Logo | `\EFI\visor\logo.png` | Used when no logo file is found. |
| Default wallpaper | `\EFI\visor\backgrounds\default.png` | Used when the configured wallpaper or `default.png` is missing. |
| Icons | `\EFI\visor\icons\*.png` | Used when the icon file is missing on the ESP. |
| Filesystem drivers | `\EFI\visor\drivers\*_x64.efi` | Loaded for any driver not already present on the ESP. |

Files on the ESP always win: the embedded copies are consulted only after the
normal file lookup fails, so editing `boot.conf`, replacing the logo or
dropping a custom driver into `\EFI\visor\drivers\` keeps working exactly as
before.

Only `default.png` is embedded to keep the EFI image reasonable (~7 MB); the
other wallpapers (`bg0.png` .. `bg4.png`) are available in the full bundle and
can be copied to `\EFI\visor\backgrounds\` if wanted.

## Building the bundle

```sh
make PROFILE=full
make bundle PROFILE=full      # writes build/visor-x64-full.zip
```

`tools/embed_resources.py` generates the embedded resource table at build
time; `tools/make_bundle.py` builds the zip. CI runs both and publishes
`visor_x64.efi`, `visor-x64-full.zip` and `SHA256SUMS.txt` on every `v*` tag.

## Secure Boot

Embedded drivers are loaded through `BS->LoadImage` and obey the same
SHIM_LOCK / Secure Boot checks as files on the ESP. Unsigned embedded drivers
are skipped when Secure Boot is on; put a signed driver in
`\EFI\visor\drivers\` in that case.
