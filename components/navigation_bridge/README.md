# Outdoor Navigation Bridge

`navigation_bridge` keeps the board-side outdoor navigation state. The phone
owns GPS, map search, route planning, rerouting, and optional offline maps. The
ESP32-P4 board only receives compact navigation facts and combines them with
camera recognition and voice output.

HTTP endpoints started after Wi-Fi gets an IP address:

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
