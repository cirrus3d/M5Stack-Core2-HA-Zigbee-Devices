# M5Stack Core2 HA Zigbee Devices

A touch panel for the M5Stack Core2 that controls your Zigbee devices through Home Assistant.

It shows every Zigbee2MQTT cover, switch and light that Home Assistant knows about, with a toggle for each one. The list is loaded from Home Assistant at runtime, so new devices show up on their own. No need to rebuild.

[![Buy me a beer](https://img.shields.io/badge/Buy%20me%20a%20beer-PayPal-0070ba?logo=paypal&logoColor=white)](https://www.paypal.com/donate/?business=kyriakos.terzopoulos%40gmail.com&item_name=Buy+me+a+beer&currency_code=EUR)

## What you need

- M5Stack Core2
- Home Assistant with the MQTT integration and Zigbee2MQTT
- A 2.4 GHz Wi-Fi network
- [PlatformIO](https://platformio.org/) (the VS Code extension or the CLI)

## Setup

1. Clone the repo:

   ```
   git clone https://github.com/cirrus3d/M5Stack-Core2-HA-Zigbee-Devices.git
   cd M5Stack-Core2-HA-Zigbee-Devices
   ```

2. Create a long-lived access token in Home Assistant:
   open your profile, go to **Security**, then **Long-lived access tokens**, and click **Create token**.

3. Copy the secrets template and fill it in:

   ```
   cp include/secrets.example.h include/secrets.h
   ```

   ```c
   #define WIFI_SSID "your-wifi-name"
   #define WIFI_PASS "your-wifi-password"
   #define HA_URL    "http://192.168.1.10:8123"   // no trailing slash
   #define HA_TOKEN  "your-long-lived-token"
   ```

   `secrets.h` is in `.gitignore`, so it won't be committed.

4. Set your serial port in `platformio.ini` (`upload_port` and `monitor_port`, default `COM6`). On Linux or macOS this is something like `/dev/ttyUSB0` or `/dev/cu.usbserial-XXXX`.

5. Build and flash:

   ```
   pio run -t upload
   ```

6. Check the serial log (optional):

   ```
   pio device monitor
   ```

   On Windows you can also run `.\tools\serial-log.ps1`, which resets the board and prints the log. You should see something like `[net] state=3 http=200 devices=12`.

## How to use

- Tap a toggle to turn a device on or off. For covers, on means open and off means closed.
- The red square next to a cover stops it while it's moving.
- Drag up and down to scroll.
- Bottom buttons: left is page up, middle jumps to the top, right is page down.
- Amber rows are Zigbee2MQTT groups. They are listed first.
- Greyed out rows are devices that are currently unavailable.
- The screen dims after 20 seconds and turns off after 40. Touch it to wake it up; that first touch does nothing else.

### Header bar

- Battery icon and percentage. The icon is green, amber or red depending on the charge, and shows a bolt while charging.
- Connection status on the right:
  - green dot, `OK`: connected
  - amber dot, `WiFi...`: connecting to Wi-Fi
  - red dot, `HA err N`: Home Assistant returned an error (for example 401 means the token is wrong)
  - red dot, `setup`: `secrets.h` still has the placeholder values

## How it works

While the screen is on, every 3 seconds the Core2 sends one request to the Home Assistant `/api/template` endpoint. The template lists all MQTT `cover`, `switch` and `light` entities (skipping the Zigbee2MQTT bridge) with their state and name. Tapping a toggle calls the matching Home Assistant service (`cover.open_cover`, `cover.close_cover`, `cover.stop_cover`, `homeassistant.turn_on` or `homeassistant.turn_off`).

The UI uses a font with Greek support, so device names in Greek show up correctly.

## Battery

- On battery, once the screen turns off the Core2 goes into light sleep: Wi-Fi is off and the CPU is halted until you touch the screen. After a wake-up it needs a few seconds to reconnect (the header shows `WiFi...`); taps made in the meantime are sent as soon as it is back.
- On USB power it does not sleep. The screen still turns off, but it stays connected and responds right away.
- While awake, the CPU runs at 160 MHz instead of 240 MHz and the screen is redrawn only when something changes.
- The IMU, microphone, speaker and the 5 V output on the expansion port are switched off. Set `cfg.output_power = true` in `setup()` if you power a module from the Core2.
- The timeouts and brightness are constants near the top of the UI section in `src/main.cpp` (`DIM_AFTER_MS`, `OFF_AFTER_MS`, `BRIGHT_ON`, `BRIGHT_DIM`, `CPU_MHZ`).

## Notes

- HTTPS works, but the certificate is not checked (`setInsecure`). This is meant for a home network with a self-signed certificate. Use it on your LAN only.
- The header title is in Greek ("Συσκευές Zigbee"). Change it in `drawHeader()` in `src/main.cpp` if you like.

## Support

If you find this useful, you can [buy me a beer](https://www.paypal.com/donate/?business=kyriakos.terzopoulos%40gmail.com&item_name=Buy+me+a+beer&currency_code=EUR). Thanks!

## License

MIT. See [LICENSE](LICENSE).
