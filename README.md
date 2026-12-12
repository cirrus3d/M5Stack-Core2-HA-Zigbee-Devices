# HomeStack Device Manager

Touch panel firmware for the M5Stack Core2. It lists every Zigbee2MQTT cover, switch
and light that Home Assistant knows about and gives each one a toggle
(covers: on = open, off = closed, plus a stop button). The list is discovered at
runtime, so newly paired devices show up without rebuilding.

## Setup

1. Edit `include/secrets.h`: Wi-Fi password and a Home Assistant long-lived access
   token (HA → profile → Security → Long-lived access tokens).
2. Build and flash (Core2 on COM6, see `platformio.ini`):

   ```powershell
   pio run -t upload
   ```

3. Check the log: `.\tools\serial-log.ps1` — expect `[net] state=3 http=200 devices=N`.

## Use

- Tap a switch to open/close (or turn on/off); the red square stops a moving shutter.
- Drag to scroll. Bottom buttons: left = page up, middle = top, right = page down.
- Amber rows are Zigbee2MQTT groups.
- The screen dims after a minute; the first touch only wakes it.
- Header dot: green = connected, amber = Wi-Fi connecting, red = Home Assistant error.
