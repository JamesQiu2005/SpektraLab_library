"""Exercise the actual macOS Trash on an isolated, disposable APFS volume."""
from contextlib import closing, contextmanager
from pathlib import Path
import fcntl
import json
import os
import sqlite3
import subprocess
import sys
import tempfile
import uuid


@contextmanager
def scratch_volume():
    with tempfile.TemporaryDirectory(prefix="spklib-trash-") as temp:
        name = "spklib-test-" + uuid.uuid4().hex[:12]
        image = str(Path(temp) / "scratch.dmg")
        root = Path("/Volumes") / name
        assert not root.exists()
        subprocess.run(["hdiutil", "create", "-quiet", "-size", "100m", "-fs", "APFS",
                        "-volname", name, image], check=True)
        subprocess.run(["hdiutil", "attach", "-quiet", "-nobrowse", "-noautoopen",
                        "-mountpoint", str(root), image], check=True)
        try:
            if not root.is_mount() or root.stat().st_dev == Path.home().stat().st_dev:
                raise RuntimeError("test requires its own mounted volume")
            yield root
        finally:
            subprocess.run(["hdiutil", "detach", "-quiet", str(root)], check=True)


@contextmanager
def helper(host):
    with subprocess.Popen([host], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as proc:
        assert json.loads(proc.stdout.readline())["event"] == "ready"

        def call(method, **params):
            print(json.dumps(dict(id=1, method=method, params=params)), file=proc.stdin, flush=True)
            reply = json.loads(proc.stdout.readline())
            if "error" in reply:
                raise RuntimeError(str(reply["error"]))
            return reply["result"]

        try:
            yield call
        finally:
            call("host.shutdown")
            assert proc.wait(timeout=10) == 0


def check(host, root, kind):
    work = root / kind
    work.mkdir()
    card = work / "Card"
    card.mkdir()
    with helper(host) as call:
        library = call("library.create", kind=kind, path=str(work / "Library"))["library"]

        def request(method, **p):
            return call(method, library=library, **p)

        def add(name, payload, mode="reference"):
            original = card / name
            original.parent.mkdir(exist_ok=True, parents=True)
            original.write_bytes(payload)
            result = request("images.add", items=[str(original)], mode=mode)["results"][0]
            return dict(image=result["image"], path=result.get("stored_at", str(original)))

        def flag(*items, enabled=True):
            request("images.trash", images=[x["image"] for x in items], trashed=enabled)

        def move(*items):
            return request("images.move_to_system_trash", items=list(items))

        a = add("1/同名.NEF", b"photo one")
        b = add("2/同名.NEF", b"photo two")
        c = add("3.jpg", b"photo 003", "copy")
        d = add("4.jpg", b"photo 004")
        e = add("5.jpg", b"photo 005")
        f = add("6.jpg", b"photo 006")
        g = add("7.jpg", b"photo 007")
        flag(a, b, c, d, e, f, g)
        assert all(Path(x["path"]).is_file() for x in (a, b, c, d, e, f, g))
        flag(d, enabled=False)
        assert move(d)["refused"][0]["code"] == "not_trashed"
        assert move(dict(a, path=b["path"]))["refused"][0]["code"] == "changed"
        print(kind, "ok   flag, restore and mismatched path", flush=True)
        moved = card / "saved.jpg"
        Path(e["path"]).rename(moved)
        Path(e["path"]).write_bytes(b"imposter!")
        Path(f["path"]).rename(card / "kept.jpg")
        Path(f["path"]).symlink_to(card / "kept.jpg")
        Path(g["path"]).rename(card / "away.jpg")
        with open(a["path"], "rb") as one, open(b["path"], "rb") as two, open(c["path"], "rb") as three:
            result = move(a, b, c, a, d, e, f, g)
            assert result["removed"] == 3 and result["files_moved"] is True, result
            assert {x["image"] for x in result["refused"]} == {x["image"] for x in (d, e, f, g)}, result
            locations = set()
            for fd, content in ((one, b"photo one"), (two, b"photo two"), (three, b"photo 003")):
                # F_GETPATH inspects only our already-open files. Do not list anyone's Trash.
                path = Path(os.fsdecode(fcntl.fcntl(fd, getattr(fcntl, "F_GETPATH", 50), bytes(1024)).split(b"\0")[0]))
                assert path.is_relative_to(root / ".Trashes") and fd.read() == content, path
                locations.add(path)
            assert len(locations) == 3
        assert all(not Path(x["path"]).exists() for x in (a, b, c))
        assert (card / "3.jpg").read_bytes() == b"photo 003"
        assert Path(d["path"]).read_bytes() == b"photo 004"
        assert Path(e["path"]).read_bytes() == b"imposter!" and moved.read_bytes() == b"photo 005"
        assert Path(f["path"]).is_symlink() and (card / "kept.jpg").read_bytes() == b"photo 006"
        assert (card / "away.jpg").read_bytes() == b"photo 007"
        assert move(a)["refused"][0]["code"] == "not_found"
        print(kind, "ok   distinct .Trashes files, exact bytes, copy, refusals and duplicate IDs", flush=True)
        library_path = request("library.info")["path"]
        request("library.close")
        library = call("library.open", path=library_path)["library"]
        page = request("images.list", include_trashed=True)
        assert {row["uuid"] for row in page["images"]} == {x["image"] for x in (d, e, f, g)}
        assert sum(row["trashed"] for row in page["images"]) == 3
        print(kind, "ok   partial success persists after close and reopen", flush=True)

        # Paths can arrive through plain Finder folder sources. They are
        # protected even when the app fails to classify their parent.
        session_item = add("Shoot/Capture/from-session.jpg", b"session")
        package_item = add("Originals.cocatalog/Originals/linked.jpg", b"catalog")
        (card / "Shoot/Shoot.cosessiondb").write_bytes(b"read-only")
        flag(session_item, package_item)
        protected = move(session_item, package_item)
        assert protected["removed"] == 0 and not protected["files_moved"]
        assert [row["code"] for row in protected["refused"]] == ["read_only"] * 2
        assert Path(session_item["path"]).read_bytes() == b"session"
        assert Path(package_item["path"]).read_bytes() == b"catalog"

        # Composite rows refer to the recipe itself. No input path is followed.
        descriptors = [add("two." + suffix, json.dumps({"source": d["path"]}).encode())
                       for suffix in ("spektrapair", "spektradouble")]
        for item in descriptors:
            rewrite = card / ".rewrite"
            rewrite.write_bytes(json.dumps({"source": d["path"], "edited": True}).encode())
            rewrite.replace(item["path"])
        sidecar = add("another.xmp", b"metadata")
        flag(*descriptors, sidecar)
        composite = move(*descriptors, sidecar)
        assert composite["removed"] == 2 and composite["refused"] == [
            dict(image=sidecar["image"], code="changed")], composite
        assert all(not Path(x["path"]).exists() for x in descriptors)
        assert Path(d["path"]).read_bytes() == b"photo 004"
        assert Path(sidecar["path"]).read_bytes() == b"metadata"
        late = add("late.spektradouble", b"flagged")
        flag(late)
        rewrite.write_bytes(b"replaced")
        rewrite.replace(late["path"])
        flag(late)
        assert move(late)["refused"][0]["code"] == "changed"
        assert Path(late["path"]).read_bytes() == b"replaced"
        print(kind, "ok   composite recipes move without their inputs or sidecars", flush=True)

        locked = add("Locked/denied.jpg", b"no write access")
        flag(locked)
        parent = Path(locked["path"]).parent
        parent.chmod(0o555)
        try:
            denied = move(locked)
            assert denied["removed"] == 0 and not denied["files_moved"], denied
            assert denied["refused"][0]["code"] == "trash_failed", denied
            assert Path(locked["path"]).read_bytes() == b"no write access"
            assert request("image.get", image=locked["image"])["trashed"]
        finally:
            parent.chmod(0o755)
        print(kind, "ok   Capture One paths and denied system moves retain photos and records", flush=True)

        if kind == "catalog":
            # A second writer can re-link a folder after the first file commits.
            # Inject the same state change between items using a database trigger.
            pair = [add("Multi/" + name, name.encode()) for name in ("one.jpg", "two.jpg")]
            flag(*pair)
            first, second = sorted(pair, key=lambda x: x["image"])
            with closing(sqlite3.connect(Path(library_path) / "Library.spkdb")) as db, db:
                db.execute("CREATE TRIGGER relocate AFTER DELETE ON image BEGIN "
                           "UPDATE path_location SET relinked_dir='/offline' WHERE id=OLD.location_id; END")
            batch = move(*pair)
            assert batch["removed"] == 1 and batch["refused"] == [
                dict(image=second["image"], code="changed")], batch
            assert not Path(first["path"]).exists() and Path(second["path"]).is_file()
            with closing(sqlite3.connect(Path(library_path) / "Library.spkdb")) as db, db:
                db.execute("DROP TRIGGER relocate")
            print(kind, "ok   path change between commits refuses the next move", flush=True)

            # Inject a failed SQLite deletion after the system move. Neither the photo
            # nor the row may disappear, and the file must be restored without overwriting.
            guard = add("8.jpg", b"recover")
            flag(guard)
            with closing(sqlite3.connect(Path(library_path) / "Library.spkdb")) as db, db:
                db.execute("CREATE TRIGGER refuse BEFORE DELETE ON image BEGIN SELECT RAISE(ABORT, 'test'); END")
            refused = move(guard)
            assert refused["removed"] == 0 and refused["refused"][0]["code"] == "record_failed", refused
            assert Path(guard["path"]).read_bytes() == b"recover"
            assert request("image.get", image=guard["image"])["trashed"]
            print(kind, "ok   database failure after move restores file and retains row", flush=True)


if __name__ == "__main__":
    if not __debug__:
        raise SystemExit("assertions are required")
    host = sys.argv[1] if len(sys.argv) > 1 else "build/spklib-host"
    with scratch_volume() as volume:
        for source in ("catalog", "session"):
            check(host, volume, source)
    print("system Trash checks passed")
