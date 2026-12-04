# Telemetry viewer

Install dependencies in the Python environment used to run the viewer:

```powershell
python -m pip install -r tools/requirements-telemetry.txt
```

For Bluetooth, enable the computer's Bluetooth adapter and power the primary
board with firmware containing the BLE telemetry service. Run:

```powershell
python tools/usb_telemetry_viewer.py --bluetooth
```

The board advertises as **Backseat Minder**. The app pairs using an encrypted,
bonded BLE connection; approve an operating system pairing prompt if shown.
To select one of several boards, supply its Bluetooth address (or advertised
name): `--bluetooth AA:BB:CC:DD:EE:FF` (replace with your board's address).
Use the address discovered for your board;
its BLE address can differ from the Wi-Fi address printed by the flasher.

The existing USB command still works:

```powershell
python tools/usb_telemetry_viewer.py --port COM4
```

Both transports feed the same dashboard: sensor charts, detections, driver RSSI,
visible and thermal images, cellular event history, and three alert test buttons.
Commands are submitted once and never replayed after a disconnect. Bluetooth
camera previews now target up to 3 FPS, matching the camera producer. Actual
Bluetooth speed depends on JPEG size, negotiated MTU and link congestion and may
be lower than USB. Old image frames are replaced rather than
building an unbounded backlog; sensor and driver packets take priority.

- **Test SMS** sends a test message once to each saved driver or emergency contact number.
- **Test Call to 911** places a live call, plays the recording, and hangs up when playback finishes. It uses the **Emergency alerts** setting in device setup. Arrange the test with your [local dispatch center via its non-emergency number](https://www.911.gov/calling-911/frequently-asked-questions/).
- **Test Horn** runs one short horn burst.

The buttons require updated primary and secondary firmware. For live SMS and
voice, use the `esp32_wroom_32_alerts` secondary environment. An active alert
takes priority over a test. The primary drops unsent test texts and requests
that the secondary stop the current test if an alert starts. An SMS already
submitted to the modem needs to finish before it can accept the next action.

Driver detection continues to scan for the fob while telemetry is connected.
The viewer does not keep the board awake. During driver-triggered deep sleep,
Bluetooth disconnects and the dashboard retains the last driver report; the app
automatically scans and reconnects when the board wakes. A short beacon-only
wake can finish before the computer reconnects. Sensors and cameras are only
available while the board is in active monitoring mode.

If Windows has a stale bond after erasing the board's NVS, remove **Backseat
Minder** from Windows Bluetooth settings and reconnect to pair again.

## Protocol

Service: `8d7c0001-3e91-4d8b-9f2a-5b6c7d8e9010`.
Notification TX characteristic: `8d7c0002-3e91-4d8b-9f2a-5b6c7d8e9010`.
Command RX characteristic: `8d7c0003-3e91-4d8b-9f2a-5b6c7d8e9010`.
Subscription and commands require link encryption. RX accepts `SEND_SMS\n`,
`TEST_CALL\n`, and `TEST_HORN\n`, each as a single write with response. The
firmware provides all destinations and message content.

Each notification is a 16-byte big-endian header (`4sIII`: packet magic,
sequence, payload offset, total payload length), followed by payload bytes.
Packets of different types may interleave. The receiver checks sequence, length,
and contiguous offsets before delivering a complete packet to the same parser
used by USB. A disconnect discards incomplete packets and queued commands.
