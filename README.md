# DSimmich

Status: pending hardware test

Upload Nintendo DSi Camera photos from the SD card to a self-hosted
[Immich](https://immich.app) server, straight from the DSi.

## How it works

First launch, the app connects to Wi-Fi using the console's saved settings
(DSi advanced slots 4-6 support WPA2) and shows a pairing code and QR code.
Scan the QR with your phone, enter your Immich server address and login on
the page the DSi serves, and the app creates its own upload-only API key.
Your password is never stored. The key is named "DSimmich" in Immich
settings and can be revoked there anytime.

After setup, the main menu offers touch buttons (D-pad and A work too):
Sync new photos, Choose photos, Test connection, Setup / pairing, Unpair,
Exit. Nothing uploads automatically; sync asks for confirmation first and
can be cancelled mid-run. Already-uploaded photos are tracked on the SD
and skipped; Immich also dedupes by checksum.

For OAuth or 2FA accounts, you can type an API key into the setup page
on your phone instead of logging in.

## Hardware budget

Designed for the DSi and DSi XL (same hardware, XL screens are larger at
the same 256x192 resolution):

- RAM: about 392 KB total (code, data, buffers) of the DSi's 16 MB
- CPU: ARM9 at 133 MHz in DSi mode; uploads stream in 4 KB chunks and
  previews decode at quarter scale, so nothing loads a whole photo
- VRAM: console in bank A, preview bitmap in bank B, QR in bank C
- Screens: 256x192 each, 32x24 text grid, touch targets at least 16 px

Hardware test on a real DSi is still pending.

## Requirements

- Nintendo DSi with homebrew that can launch .nds files in DSi mode
  (Unlaunch / TWiLight Menu), SD card in the console
- Wi-Fi network saved in the DSi System Settings (slots 4-6 for WPA2)
- Immich reachable over plain HTTP on the LAN, for example
  `http://192.168.1.10:2283`. The DSi cannot do modern TLS, so an
  HTTPS-only address will not work. Most self-hosted setups expose the
  HTTP port on the LAN even behind an HTTPS reverse proxy.
- Photos saved to the SD card in the Camera app (system-memory photos are
  not read)

## Photo preview

In Choose photos, press SELECT to toggle preview mode. The highlighted
photo is decoded on the DSi and shown on the top screen at 160x120 with
its info underneath, while the bottom screen keeps the selectable list.
Scrolling with the D-pad or tapping a photo updates the preview. L/R page
through the list.

## Build

Install [BlocksDS](https://blocksds.skylyrac.net/docs/setup/), then:

```
export BLOCKSDS=/opt/wonderful/thirdparty/blocksds/core
make
```

Produces `dsimmich.nds`. Copy it to the SD card and launch it.

Config and upload history live in `sd:/dsimmich/` and are managed by the
app; you never need to edit them. Use Unpair in the menu to reset.

## Security notes

Setup and uploads travel over plain HTTP on your LAN, including the login
during pairing. Only pair on a network you trust. The stored API key can
only upload assets; it cannot read, delete, or change anything.

## Credits

Built with BlocksDS, libnds, and DSWiFi. QR codes by Nayuki's qrcodegen (MIT) and JPEG preview by ChaN's
TJpgDec (vendored in `source/`).

License: to be decided before first public release.

*Made with help of AI. "Vibe coded" programs should be reviewed before use.*
