#!/usr/bin/env python3
"""Everyday work in an encrypted root: adding a few files seals them behind the gallery without the processing screen,
the toast says they were added only once they are sealed, locking never shows the lock screen over the unlock screen
(also from the decoy gallery), and locking while files are being added stops the import and leaves nothing plain.
Usage: test_vault_flows.py APP_BINARY WORK_DIR. WORK_DIR is new and inside ROOM237_QA_FENCE. Writes results.json there.
Needs a QA build: it confirms with the test factor."""
import json, os, sys, time, traceback
from pathlib import Path
sys.path.insert(0, str(Path(__file__).parent))
from qa import App, require_fenced
from PIL import Image

binary, work = sys.argv[1], Path(sys.argv[2])
require_fenced(work)
work.mkdir(parents=True, exist_ok=False)
results = []
PASSWORD, DECOY = "correct horse battery", "decoy staple"


def check(name, ok, detail=""):
    results.append(dict(case=name, ok=bool(ok), detail=str(detail)[:600]))
    print(("ok  " if ok else "FAIL"), name, detail if not ok else "", flush=True)


def wait(fn, timeout=30, step=.1):
    end = time.time() + timeout
    while time.time() < end:
        if fn():
            return True
        time.sleep(step)
    return bool(fn())


def plain(album, prefix):
    """Originals still under their plain names in an album folder."""
    return sorted(f.name for f in album.iterdir() if f.is_file() and f.name.startswith(prefix))


def noise(path, width=2400, height=1800):
    # Random pixels compress badly: large files whose encryption takes a moment.
    Image.frombytes("RGB", (width, height), os.urandom(width * height * 3)).save(path, quality=95)


def send(app, operation, **params):
    """Sends an operation without waiting; its answer is collected by later calls into app.events."""
    app.seq += 1
    app.conn.sendall(json.dumps({"id": app.seq, "op": operation, **params}).encode() + b"\n")
    return app.seq


def answered(app, ident):
    app.op("ping")  # Reads the socket: answers to earlier operations land in app.events.
    return next((m for m in app.events if m.get("id") == ident), None)


app = None
try:
    root, decoy, incoming, profile = work / "lib", work / "decoy", work / "incoming", work / "profile"
    (root / "Album").mkdir(parents=True)
    for i in range(3):
        Image.new("RGB", (320, 240), (i * 70, 40, 90)).save(root / "Album" / f"base-{i}.jpg", quality=92)
    decoy.mkdir()
    Image.new("RGB", (200, 200), (10, 200, 10)).save(decoy / "cat.jpg")
    incoming.mkdir()
    few = []
    for i in range(12):
        few.append(incoming / f"few-{i:02d}.jpg")
        noise(few[-1])
    many = []
    for i in range(70):
        many.append(incoming / f"many-{i:02d}.jpg")
        Image.new("RGB", (640, 480), (i * 3 % 255, 120, 30)).save(many[-1], quality=90)

    app = App(binary, root, profile, log=work / "app.log")
    app.wait_albums()
    app.wait_idle(120)
    settings = app.op("core_call", method="get_settings")
    settings["privacy"].update(enabled=True, hardening=True)
    app.op("choose_root", kind="decoy", path=str(decoy))
    app.op("apply_settings", settings=settings)
    wait(lambda: "encryptOffer" in app.op("vault_state")["panels"])
    app.op("encrypt_offer", choice="encrypt")
    wait(lambda: "hardeningSetup" in app.op("vault_state")["panels"])
    app.op("hardening_setup", password=PASSWORD, decoy=DECOY, kinds=["test"])
    check("setup: the root is encrypted", wait(lambda: json.loads((root / ".room237-vault").read_text())["state"] == "encrypted", 120))
    check("setup: the processing screen is gone", wait(lambda: not app.op("processing_state")["visible"], 30), app.op("processing_state"))
    app.wait_albums()

    # A few files: sealed behind the gallery, the toast waits for them.
    app.op("import_prepare", paths=[str(p) for p in few])
    ident = send(app, "import_run", album="Album")
    screen, seen, early = False, False, []
    end = time.time() + 120
    while time.time() < end and not seen:
        screen |= app.op("processing_state")["visible"]
        if any(t.startswith("Added 12") for t in app.op("toasts")["texts"]):
            seen, early = True, plain(root / "Album", "few-")
        time.sleep(0.05)
    check("few files: the toast says they were added", seen, app.op("toasts"))
    check("few files: when the toast says added, nothing is left plain", seen and early == [], early)
    check("few files: the processing screen never covers the room", not screen)
    check("few files: the import finished", wait(lambda: answered(app, ident) is not None, 60), app.events[-3:])
    check("few files: all sealed on disk", wait(lambda: not plain(root / "Album", "few-"), 60), plain(root / "Album", "few-"))
    check("few files: listed by their names", wait(lambda: sum(l.startswith("few-") for l in app.op("inventory", album="Album")["labels"]) == 12, 30), app.op("inventory", album="Album"))

    # Locking: the unlock screen, never the lock screen over it.
    app.op("set_locked", locked=True)
    state, privacy = app.op("vault_state"), app.op("privacy_state")
    check("lock: the unlock screen shows", state["visible"], state)
    check("lock: no lock screen over it", not privacy["locked"], privacy)
    app.op("set_locked", locked=True)
    check("lock again on the unlock screen: still no lock screen", not app.op("privacy_state")["locked"] and app.op("vault_state")["visible"])

    # The decoy gallery locks back to the unlock screen of the real root. After a restart the password is asked.
    app.close()
    app = App(binary, root, profile, log=work / "app.log")
    wait(lambda: app.op("vault_state")["visible"] and app.op("vault_state")["passwordShown"])
    fake = app.op("vault_unlock_ui", password=DECOY)
    check("decoy: the decoy gallery opens", not fake["visible"] and app.op("vault_state")["decoy"], app.op("vault_state"))
    app.op("set_locked", locked=True)
    state, privacy = app.op("vault_state"), app.op("privacy_state")
    check("decoy lock: back to the unlock screen of the real root", state["visible"] and state["unlockRoot"] == str(root) and not state["decoy"], state)
    check("decoy lock: no lock screen", not privacy["locked"], privacy)

    unlocked = app.op("vault_unlock_ui", password=PASSWORD)
    check("unlock: the password and the factor unlock", not unlocked["visible"] and not unlocked["error"], unlocked)
    app.wait_albums()

    # Locking while files are being added: the import stops, and nothing stays plain in the root.
    app.op("import_prepare", paths=[str(p) for p in many])
    ident = send(app, "import_run", album="Album")
    time.sleep(0.3)
    app.op("set_locked", locked=True)
    check("lock during import: the unlock screen shows", app.op("vault_state")["visible"])
    check("lock during import: the import stops", wait(lambda: answered(app, ident) is not None, 60), app.events[-3:])
    reply = answered(app, ident) or {}
    copied = len([f for f in (root / "Album").iterdir() if f.is_file()]) - 15
    check("lock during import: not every file was added", not reply.get("ok") or copied < 70, (reply, copied))
    check("lock during import: nothing plain stays in the root", wait(lambda: not plain(root / "Album", "many-"), 60), plain(root / "Album", "many-"))
    # Removing encryption may finish behind the lock screen; it must never reopen the room by itself.
    app.op("vault_unlock_ui", password=PASSWORD)
    app.wait_albums()
    app.op("core_call", method="vault_decrypt", params={"root": str(root)})
    app.op("set_locked", locked=True)
    check("lock during removal: conversion finishes", wait(lambda: not (root / ".room237-vault").exists(), 120))
    # Drain queued final progress events before inspecting the service screen.
    time.sleep(.5)
    state = app.op("state")
    check("lock during removal: the gallery stays closed", not state.get("root"), state)
    check("lock during removal: the password screen is gone", not app.op("vault_state")["visible"])
    app.close()
except Exception:
    traceback.print_exc()
    check("suite ran", False, traceback.format_exc())
finally:
    if app:
        app.close()
    (work / "results.json").write_text(json.dumps(results, indent=1))
    print(f"{sum(r['ok'] for r in results)}/{len(results)} passed")
    sys.exit(0 if results and all(r["ok"] for r in results) else 1)
