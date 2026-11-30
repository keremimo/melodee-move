#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (C) 2026 Kerem Kilic (Ellic Studio)
"""Melodee's web page (melodee-sample's melodee/web/) on the simulated Move, as a browser on the Move's network uses it
(tools/check-sim.sh runs it beside a run of its own): the page itself, its status with a card, the card's files listed,
a folder made there (seen on this run's card, so the page is this run's) and deleted again, and Melodee's own folder
refused. Port 80, which the Move's own web server gives up while Melodee runs, else 8080.

  tests/web_check.py CARD
"""
import http.client
import json
import os
import sys
import time


def request(port, method, path):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    headers = {"Host": "localhost"}
    if method == "POST":
        headers.update({"X-Melodee": "1", "Content-Length": "0"})
    connection.request(method, path, headers=headers)
    reply = connection.getresponse()
    body = reply.read()
    connection.close()
    return reply.status, body


def main():
    card = sys.argv[1]
    port = None
    for _ in range(50):  # the page starts with the service thread
        for candidate in (80, 8080):
            try:
                status, body = request(candidate, "GET", "/status")
            except OSError:
                continue
            if status == 200 and json.loads(body).get("card"):
                port = candidate
                break
        if port:
            break
        time.sleep(0.2)
    assert port, "no web page with a card on port 80 or 8080"
    facts = json.loads(request(port, "GET", "/status")[1])
    status, page = request(port, "GET", "/")
    assert status == 200 and b"<html" in page.lower(), f"the page: {status}"
    listed = json.loads(request(port, "GET", "/list?path=")[1])
    names = [entry.get("name") for entry in listed["entries"]]
    assert "Melodee" in names, f"the card's top: {names}"
    status, _ = request(port, "POST", "/mkdir?path=&name=WebCheck")
    assert status == 200, f"mkdir: {status}"
    assert os.path.isdir(os.path.join(card, "WebCheck")), "the folder is not on this run's card: another run's page answered"
    status, _ = request(port, "POST", "/delete?path=WebCheck")
    assert status == 200 and not os.path.exists(os.path.join(card, "WebCheck")), f"delete: {status}"
    status, _ = request(port, "POST", "/delete?path=Melodee")
    assert status == 403, f"Melodee's own folder deleted: {status}"
    print(f"web: ok (port {port}, version {facts.get('version')}, {len(names)} entries at the card's top)")


if __name__ == "__main__":
    main()
