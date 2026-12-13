#!/usr/bin/env python3
"""Adds a note straight to the Anki collection, while Anki is not running.

EngHelper uses it when AnkiConnect does not answer, so Anki need not be kept
running (with its QtWebEngine processes) only to take cards. The note is the
one AnkiConnect's addNote takes (its "note" parameter), as JSON in the file
given: deckName, modelName, tags, fields, and "audio", "picture" with the
media to add to fields ("path" or base64 "data", "filename", "fields").

The collection is ~/.local/share/Anki2/<profile>/collection.anki2: the only
profile, or the one given by --profile. Anki locks it while running.

Prints the error and exits with 1 if the note is not added. Needs the `anki`
Python package, which comes with Anki.
"""

import argparse
import base64
import json
import os
import sys
from pathlib import Path


def anki_base() -> Path:
    data = os.environ.get("XDG_DATA_HOME") or str(Path.home() / ".local/share")
    return Path(data) / "Anki2"


def collection_path(profile: str | None) -> Path:
    base = anki_base()
    if profile:
        path = base / profile / "collection.anki2"
        if not path.exists():
            raise RuntimeError(f"no Anki profile {profile!r} in {base}")
        return path
    found = sorted(base.glob("*/collection.anki2"))
    if not found:
        raise RuntimeError(f"no Anki collection in {base}")
    if len(found) > 1:
        names = ", ".join(p.parent.name for p in found)
        raise RuntimeError(f"several Anki profiles ({names}), pick one with --profile")
    return found[0]


def media_data(media: dict) -> bytes:
    if "data" in media:
        return base64.b64decode(media["data"])
    return Path(media["path"]).read_bytes()


def add_note(collection: Path, spec: dict) -> None:
    # imported here: without Anki the error is printed like the others
    from anki.collection import Collection
    from anki.notes import NoteFieldsCheckResult

    col = Collection(str(collection))
    try:
        model = col.models.by_name(spec["modelName"])
        if not model:
            raise RuntimeError(f"model was not found: {spec['modelName']}")
        note = col.new_note(model)
        for name, value in spec.get("fields", {}).items():
            if name in note:
                note[name] = value
        note.tags = spec.get("tags", [])
        # as AnkiConnect: audio as [sound:], pictures as <img>, appended
        for kind, tag in (("audio", "[sound:{}]"), ("picture", '<img src="{}">')):
            for media in spec.get(kind, []):
                name = col.media.write_data(media["filename"], media_data(media))
                for field in media.get("fields", []):
                    if field in note:
                        note[field] += tag.format(name)
        state = note.fields_check()
        if state == NoteFieldsCheckResult.DUPLICATE:
            raise RuntimeError("cannot create note because it is a duplicate")
        if state == NoteFieldsCheckResult.EMPTY:
            raise RuntimeError("cannot create note because it is empty")
        col.add_note(note, col.decks.id(spec["deckName"]))
    finally:
        col.close()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("note", help="JSON file with the note, as AnkiConnect's addNote takes it")
    parser.add_argument("--profile", help="Anki profile, if there are several")
    args = parser.parse_args()
    try:
        spec = json.loads(Path(args.note).read_text())
        add_note(collection_path(args.profile), spec)
    except Exception as e:
        # "database is locked": Anki is running, but without AnkiConnect
        print(e, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
