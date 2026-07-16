#!/usr/bin/env python3
"""Send outdoor navigation test messages to the board."""

import argparse
import getpass
import json
import os
import ssl
import urllib.request


def post_json(url: str, payload: dict, token: str, tls_context) -> None:
    data = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    req = urllib.request.Request(
        url,
        data=data,
        headers={
            "Authorization": f"Bearer {token}",
            "Content-Type": "application/json",
        },
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=10, context=tls_context) as resp:
        print(resp.read().decode("utf-8", errors="replace"))


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", required=True, help="Board IP address, for example 192.168.43.20")
    parser.add_argument("--port", type=int, default=8080)
    parser.add_argument("--ca-cert", help="PEM certificate used to verify the board HTTPS server")
    parser.add_argument("--insecure-http", action="store_true",
                        help="Use plain HTTP only when the firmware development transport is selected")
    parser.add_argument("--token-env", default="NAVIGATION_BRIDGE_TOKEN",
                        help="Environment variable containing the pairing token")
    sub = parser.add_subparsers(dest="cmd", required=True)

    nav = sub.add_parser("nav")
    nav.add_argument("--destination", default="上海图书馆")
    nav.add_argument("--street", default="淮海中路")
    nav.add_argument("--action", default="right_turn")
    nav.add_argument("--action-text", default="右转")
    nav.add_argument("--distance-next", type=int, default=42)
    nav.add_argument("--distance-destination", type=int, default=380)
    nav.add_argument("--route-state", default="on_route", choices=["on_route", "off_route", "arrived"])
    nav.add_argument("--heading", type=int, default=92)
    nav.add_argument("--accuracy", type=int, default=8)

    ask = sub.add_parser("ask")
    ask.add_argument("question")

    args = parser.parse_args()
    token = os.environ.get(args.token_env, "")
    if not token:
        token = getpass.getpass("Navigation pairing token: ")
    if len(token) < 16:
        parser.error("the pairing token must contain at least 16 characters")

    if args.insecure_http:
        scheme = "http"
        tls_context = None
    else:
        if not args.ca_cert:
            parser.error("--ca-cert is required for HTTPS certificate verification")
        scheme = "https"
        tls_context = ssl.create_default_context(cafile=args.ca_cert)

    base = f"{scheme}://{args.host}:{args.port}"
    if args.cmd == "nav":
        payload = {
            "type": "nav_update",
            "lat": 31.2304,
            "lng": 121.4737,
            "accuracy_m": args.accuracy,
            "heading_deg": args.heading,
            "speed_mps": 0.8,
            "destination": args.destination,
            "street": args.street,
            "next_action": args.action,
            "next_action_text": args.action_text,
            "distance_to_next_m": args.distance_next,
            "distance_to_destination_m": args.distance_destination,
            "route_state": args.route_state,
        }
        post_json(f"{base}/nav_update", payload, token, tls_context)
    elif args.cmd == "ask":
        post_json(f"{base}/ask", {"question": args.question}, token, tls_context)


if __name__ == "__main__":
    main()
