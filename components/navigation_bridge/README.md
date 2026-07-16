# Outdoor Navigation Bridge

`navigation_bridge` keeps the board-side outdoor navigation state. The phone
owns GPS, map search, route planning, rerouting, and optional offline maps. The
ESP32-P4 board only receives compact navigation facts and combines them with
camera recognition and voice output.

Accepted route state is published as a navigation observation with a monotonic
state generation, timestamp, 10-second TTL, and health. The observation payload
contains only compact route facts; coordinates, street names, and destination
text are not copied onto the shared bus. TTL expiry, Wi-Fi `LOST_IP`, or HTTP
server shutdown emits a clear observation and invalidates the local route state,
so cloud-vision prompts cannot reuse an old route indefinitely.

The server is disabled by default even after Wi-Fi gets an IP address. For a
product build, select `HTTPS` in `idf.py menuconfig`, configure the pairing
token there, and provide these user-owned, git-ignored files:

```text
components/navigation_bridge/private/nav_server_cert.pem
components/navigation_bridge/private/nav_server_key.pem
```

The phone must verify that certificate (or its issuing CA). Plain HTTP is an
explicit development-only option because it exposes the Bearer token, location,
street, and destination to network observers.

Authenticated endpoints:

- `POST /nav_update`: phone sends route and GPS state.
- `POST /ask`: phone sends recognized user text to trigger camera question answering.
- `GET /nav_status`: debug endpoint for the latest route state.

Example `nav_update` body:

```json
{
  "type": "nav_update",
  "lat": 31.2304,
  "lng": 121.4737,
  "accuracy_m": 8,
  "heading_deg": 92,
  "speed_mps": 0.8,
  "destination": "上海图书馆",
  "street": "淮海中路",
  "next_action": "right_turn",
  "next_action_text": "右转",
  "distance_to_next_m": 42,
  "distance_to_destination_m": 380,
  "route_state": "on_route"
}
```

Valid `route_state` values used by the board:

- `on_route`
- `off_route`
- `arrived`

The board announces connection, upcoming turns, near-turn warnings, off-route
warnings, and arrival hints. Camera recognition remains enabled independently.

The test tool reads the token from `NAVIGATION_BRIDGE_TOKEN` or a hidden prompt;
it does not accept the token as a command-line argument:

```powershell
python tools/navigation_bridge_test.py --host 192.168.43.20 `
  --ca-cert path/to/board-ca.pem nav
```
