# spklib API spec

| | |
|---|---|
| **Version** | 0.5.2, `abi` 1, library `schema` 4 (`sdk.version` reports them) |
| **Transports** | the C ABI in `include/spklib/spklib.h`, and `spklib-host` over stdio. One method table serves both |
| **Licence** | MIT, like the rest of this repository |
| **Used by** | SpektraLab 2.0, which bundles `spklib-host` as a helper; see its `API-SPEC-library-helper.md` for how the app runs its library on this API |

A change to a method's params or result, or to an error code, bumps `abi`. A change to the library
file format bumps `schema`. Opening schema 1 or 2 migrates to schema 3 as before. Schema 3 remains readable and writable
on open. An older SDK refuses schema 4. The caller must obtain consent before `library.upgrade`.

**0.5.2** adds `images.move_to_system_trash` for confirmed deletion on macOS and
`capture_one.copy_independent` to copy both the library and its photos. Check `sdk.methods`
for each method. Existing clients retain their original record-only operations.

**0.5.1** returns `rejected` per variant in list and detail, and `clock_offset` on full images.
The `rejected: true` filter matches on the same variant as rating and colour. The `rejected` facet counts
distinct images with matching rejected variants. On schema 3, omit this filter until an explicit upgrade.

**0.5.0** adds record-only removal to independent libraries. New libraries use schema 4. An explicit
upgrade installs scan exclusions in one transaction. On schema 3, moving to Trash may create an
optional identity cache, readable by this SDK and safely ignored by older clients. The schema
also reserves rejected (variant) and clock_offset (image). Local folder sync and both Session scanners
skip forgotten file identities in this library, including across renames. Explicit `images.add` restores
eligibility. Volume UUID, file number and birth time distinguish replacements at the same path. A legacy
watched record without a snapshot or a file without reliable identity stays
in Trash. After reconnecting, put it back and trash it again to capture an identity. Unwatched records
can be forgotten offline. Linked catalogs, including legacy local rows, refuse `images.trash`,
`collection.delete` and record removal. A copy is independent. `images.remove` keeps its file check.

**0.2.0** (schema 2, abi still 1: every change is an addition an `abi` 1 client can ignore): watched
folders (`folders.*`), `images.facets`, `images.describe`, more filter keys, `title` and `created_at`
on collections, SpektraLab's own fixed rows (root, All Images, Recent Imports, Trash, In Catalog) and a
Recent Imports album per import. A 0.1.0 helper refuses a library a 0.2.0 helper has opened.

**0.3.0** (schema 3, abi still 1): `capture_one.copy` and `capture_one.update` (a Capture One catalog
copied into a new SpektraLab catalog, and later updated from it: see "Copies" below), `copied_from` in
`library.info`, `capture_one` values in `image.get` for a copied variant, and `recent_import_at` on
`images.add`. A 0.2.x helper refuses a library a 0.3.0 helper has opened.

**0.3.1** (schema 3 unchanged, abi still 1: additions only): `images.remove`, which forgets rows whose
file is gone and never touches a file, and the kind `pair` for a `.spektrapair` (a half-frame pair's
description file, listed as a row like any picture). A 0.3.0 helper opens the
same libraries; it calls such a row `other`.

**0.4.0** (schema 3 unchanged, abi still 1: additions only): `variant.delete`, and the rating,
colour-tag and keyword filter keys match an image when **any** of its present variants matches, not
only the primary (see "Variants" below). A 0.3.x helper opens the same libraries.


One surface, two transports:

- **C ABI.** `spklib_call(ctx, "images.list", "{...}", &out)` returns `SPKLIB_OK` with the result in
  `out`, or `SPKLIB_ERROR` with the error in `out`. Free `out` with `spklib_free`. See
  `include/spklib/spklib.h`.
- **stdio.** `spklib-host [--store DIR]` writes `{"event":"ready","version":…,"protocol":1}`, then
  reads one JSON request per line and writes one reply per line, in order:

```
→ {"id": 7, "method": "images.list", "params": {"library": "L1", "limit": 50}}
← {"id": 7, "result": {"total": 9657, "offset": 0, "images": [...]}}
← {"id": 8, "error": {"code": "read_only", "message": "Capture One's albums are read-only", "data": null}}
```

`host.ping` and `host.shutdown` are the host's own. stderr is a log. For one-shot use:
`spklib-host probe <catalog>` and `spklib-host call <method> '<params>'`.

Error codes: `not_found`, `invalid_params`, `read_only`, `conflict`, `source_busy`, `unsupported`,
`exists`, `in_use`, `ambiguous`, `cross_volume`, `io`, `internal`, `unknown_method`, `last_variant` (0.4.0).

`library.create`, `library.open`, `capture_one.link`, `capture_one.copy` and
`capture_one.copy_independent` return `{"library": "L1", "info": …}`.
Every method marked *L* below takes that handle as `library`. Opening a library that is already open
returns its handle.

Times: `captured_local` is the camera's wall clock, without a zone (`2024-01-08T23:39:04`). The other
times are UTC (`…Z`).

## Methods

`sdk.methods` returns this table from the binary itself.

| Method | L | Params | Result | Writes |
|---|---|---|---|---|
| `sdk.version` | | | `version`, `abi`, `schema`, `capture_one: {write_back: false, previews: false}` | |
| `capture_one.probe` | | `path`: package, `.cocatalogdb`, session folder or `.cosessiondb` | `document` (catalog/session), `document_uuid`, `format`, `journal_mode`, `fingerprint`, `counts`, `supported`, `reason` | nothing (snapshot in a temp dir) |
| `capture_one.link` | | `source`; `path`? (default `<store>/Linked/<uuid>.spkcatalog`) | handle, `info`, `sync` report | the mirror |
| `capture_one.copy` | | `source` (the `.cocatalog` package or its `.cocatalogdb`), `path` (the new `.spkcatalog`; `exists` if anything is there), `name`? (default the catalog's own), `mirror`? (a `capture_one.link` handle of the same catalog: its ratings, colour tags, trash flags and edits carry over; `conflict` for another catalog's, `invalid_params` for a library that is not a mirror) | handle, `info`, `report {images, variants, collections, folders, keywords, album_members, locations, mapped_to_fixed_rows, parents_repaired, from_mirror? {ratings, color_tags, trashed, edits}, document_uuid, format, warnings, ms {snapshot_and_read, write}}`. `collections` counts every non-folder collection carried, the five mapped onto the copy's fixed rows included | a new library only; the catalog is read through the snapshot, `source_busy` while Capture One writes |
| `capture_one.update` | L | `source`? (the catalog's new place; default `copied_from.path`, accepted only if its document UUID is the copy's), `dry_run`? (report, keep nothing), `force`? (even if unchanged) | per table (`images`, `variants`, `collections`, `folders`, `locations`, `keywords`) `{added, updated, unchanged, gone, restored, deleted_in_spektralab}`, `members {added, removed, kept}`, `conflicts_kept`, `conflicts[]` (first 50: `{table, row, field, spektralab, capture_one, baseline}`), `moved_from`?, `dry_run`, `skipped: false`, `warnings`, `ms`; or `{skipped: true, reason, fingerprint}` when the catalog is unchanged since the copy or last update. `read_only` on a library that is not a copy; `not_found` if the catalog is not at `copied_from.path` and no `source` is given | the copy |
| `library.create` | | `path`, `kind` (`catalog`/`session`), `name`?, `folders`? (session role → folder name) | handle, `info` | a new library |
| `library.open` / `library.close` | / L | `path` / — | handle, `info` / `closed` | |
| `library.info` | L | | `uuid`, `kind`, `name`, `path`, `origin {kind, path, document_uuid, format, synced_at, fingerprint, write_back}`, `copied_from` (null unless a copy: `{kind: "capture_one.catalog", path, database, document_uuid, format, fingerprint, copied_at, updated_at}`, `updated_at` null until the first update), `counts` | |
| `library.sync` | L | `force`?, `source`? (the catalog's new place) | per table `{added, updated, unchanged, removed}`, `collections.parents_repaired`, `album_members`, `warnings`, `ms`; or `{skipped: true}` | the mirror |
| `collections.list` | L | `include_removed`? | `collections[]`: `uuid`, `parent`, `kind`, `name`, `title` (the name, or a folder's own name where Capture One stores none), `position`, `origin`, `editable` (SpektraLab's albums, groups, projects, smart albums only), `created_at` (UTC; a Capture One Recent Imports album's is its import time), `image_count` (null when not computable), `folder`, `criteria`, `supported` | |
| `images.list` | L | `collection`?, `recursive`? (folders), `filter`?, `images`? (uuids), `sort` (`captured` `imported` `name` `rating` `added`), `descending`?, `offset`?, `limit`?, `include_trashed`?, `include_removed`?, `check_files`?, `full`? | `total`, `offset`, `images[]`: `uuid`, `path`, `file_name`, `kind`, `rating`, `color_tag`, `trashed`, `captured_local`, `origin`, `variants[] {uuid, position, rating, color_tag, edit_revision, origin}`, `exists`?, and with `full` the EXIF (`camera {make, model, lens}`, `exposure {…}`), size, `imported_at`, `added_at` and `described` | |
| `images.facets` | L | as `images.list`: `collection`?, `recursive`?, `filter`?, `include_trashed`? | `total`, `rating[] {value, count}`, `color_tag[]`, `kind[]`, `captured {years[], months[], days[], undated}`, `camera[] {value (model), make, count}`, `lens[]`, `keyword[]`, `edited {yes, no}`, `undescribed`. Each facet is counted with every filter key but its own. Counts are images; `rating`, `color_tag` and `keyword` count an image under each value one of its present variants has, so they may add up to more than `total` (0.4.0) | |
| `images.describe` | L | `items[] {image, metadata}` (the `images.add` metadata keys) | `updated`, `results[] {image, error?}`. Fills what is given; `read_only` per item for Capture One's | SpektraLab's rows |
| `image.get` | L | `image` | one image (full, with `exists`), `variants[]` with `local`, `capture_one {rating, color_tag, metadata, geometry, adjusted}` (a mirror's Capture One columns; in a copy, Capture One's values at the copy or last update), `edit_revision`, `albums[]` | |
| `images.lookup` | L | `paths[]` | `results[] {path, found, match {image, variant, origin_state}}` | |
| `locations.list` | L | | `locations[] {uuid, base, path, volume, relinked, origin, image_count, online}` | |
| `location.relink` | L | `location`, `path` (new folder) or `null` (undo); `all_matching`? (default true) | `path`, `online`, `relinked[]` | SpektraLab only |
| `edit.get` | L | `variant` | `revision` (0 = none), `edit` (object or null), `modified_at` | |
| `edit.put` | L | `variant`, `edit` (object), `base_revision` | `revision`, `modified_at`; `conflict` with `data.revision` | edit |
| `edit.delete` | L | `variant` | `deleted` | edit |
| `meta.set` | L | `variants[]` or `images[]` (→ first variant); `rating` 0–5 / null, `color_tag` 0–7 / null | `updated` | overrides |
| `images.trash` | L | `images[]`, `trashed` true / false / null | `updated`, `files_moved: false` | override |
| `images.move_to_system_trash` | L | `items[] {image, path}` with the UUID and absolute path shown at confirmation | `removed`, `files_moved`, `refused[] {image, code}` | Schema 4. Moves confirmed local photos to macOS Trash and removes their records individually. See [System Trash](#system-trash) |
| `capture_one.copy_independent` | | `kind` (`catalog` or `session`), `source`, `path`, `name`?, `mirror` (required for sessions) | handle, `info`, `report` with `images` and `files_copied` | New standalone library with copies of the photos. See [Independent copies](#independent-copies) |
| `library.adjust` | L | `kind` (reject or clock), `changes[] {id, from, to}` | `updated`, `files_moved: false` | 0.5.1. Independent schema 4 only. For reject, variant UUID and 0/1. For clock, image UUID and signed 32-bit cumulative seconds, stored as clock_offset. Shifts the local capture time by to minus from. Repeated IDs are invalid. Stale values or unavailable targets abort the transaction with conflict. Swap from/to for undo. |
| `library.upgrade` | L | — | `schema_version: 4` | Explicit, atomic, idempotent, independent libraries only |
| `images.forget_trashed` | L | `images[]` | `removed`, `refused[] {image, code}`, `files_moved: false`. Codes are `not_found`, `read_only`, `not_trashed`, `identity_unavailable` | Schema 4. Deduplicates UUIDs and checks current effective Trash membership inside the transaction. Removes local records with variants, edits, keywords and memberships. Only emptied local Recent Imports batches are pruned. No filesystem access. |
| `images.remove` | L | `images[]` | `removed`, `refused[] {image, code}` (`not_found`; `read_only` for Capture One's; `file_present` while the file is still there), `files_moved: false`. The rows go with their variants, edits, keywords and album places (0.3.1) | rows only, never files |
| `variant.create` | L | `image`, `from_variant`? | `variant`, `position`, `edit_copied` | variant |
| `variant.delete` | L | `variant` | `variant`, `image`, `deleted: true`, `files_moved: false`. The variant's row, edit and keywords go; the image, its file and its album places stay. `read_only` for one of Capture One's (in a mirror), `last_variant` for the image's last present variant, `not_found`, `invalid_params` (0.4.0) | variant, never a file |
| `images.add` | L | `items[]`: path or `{path, metadata}`; `mode` `reference`/`copy`; `collection`? (a SpektraLab album); `destination`? (relative folder for copies); `recent_import`? (default true); `recent_import_at`? (a UTC ISO 8601 time, `2025-11-05T04:39:00Z` or with an offset; `invalid_params` otherwise; ignored when `recent_import` is false) | `added`, `results[] {path, image, variant, existing, stored_at?, error?}`, `recent_import`? (the new Recent Imports album; in a Capture One mirror it goes under a Recent Imports row of SpektraLab's beside Capture One's, made the first time). With `recent_import_at` the album's `created_at` is that time and its name that time as `yyyy-MM-dd HH:mm` in this Mac's local zone; the albums are numbered (`position`) oldest first and the newest 20 by `created_at` are kept, so old imports added in any order keep the 20 newest. An import older than all 20 kept is trimmed at once and `recent_import` is absent. Without it the album is made now | rows; files only with `copy`, never overwriting |
| `collection.create` | L | `kind` (album/group/project/smart_album), `name`, `parent`?, `criteria`? (an `images.list` filter) | `collection` | |
| `collection.update` | L | `collection`, `name`? `parent`? `criteria`? `position`? | | |
| `collection.delete` | L | `collection`, `recursive`? | `deleted`, `images_deleted: 0` | |
| `collection.add` / `.remove` | L | `collection`, `images[]` | `added` / `removed` | |
| `folders.add` | L | `path`, `recursive`? (default true), `skip[]`? (folder names never walked, at any depth) | `folder`, `collection` (its folder row), `path`, `sync` (as one entry of `folders.sync`). The first look is an import (a Recent Imports album). Refused in a Capture One mirror (`read_only`), inside another library's package or inside this library (`invalid_params`) | rows |
| `folders.list` | L | | `folders[] {folder, path, recursive, skip, collection, online, image_count, added_at, synced_at, last_sync}` | |
| `folders.sync` | L | `folder`? (one; default every watched folder, and a session's own folder) | `folders[]`, `session`?, totals `added`, `moved`, `removed`, `restored`. Each: `path`, `offline`, `seen`, `added`, `moved`, `moved_files[]`, `removed`, `restored`, `updated`, `unchanged`, `ms` | rows only, never files |
| `folders.remove` | L | `folder` | `removed`, `images_removed: 0` (the images stay) | |
| `session.folders` | L | | `root`, `folders[] {location, path, relative_path, role, outside_session, exists, image_count}` | |
| `session.scan` | L | | `seen`, `added`, `missing` | rows |
| `session.move` | L | `images[]`, `to` (`capture`/`selects`/`output`/`trash` or a relative folder), `on_conflict` `fail`/`suffix` | `moved[] {image, from, to}`, `conflicts[]` | **files**, SpektraLab sessions only |
| `session.restore` | L | `images[]`, `on_conflict`? | as `session.move` | **files** |
| `session.trash.plan` | L | | `files[] {image, path}` | |
| `session.trash.commit` | L | `removed_paths[]` (files the app moved to the macOS Trash) | `dropped`, `refused[]` | rows |

Filter keys: `min_rating`, `max_rating`, `ratings[]` (any of), `color_tags[]`, `kinds[]` (`raw` `raster`
`movie` `pair` `other`; `pair` since 0.3.1), `text` (file or display name), `captured_from`, `captured_to` (`YYYY-MM-DD[THH:MM:SS]`,
half-open), `camera_model`, `camera_models[]` and `lenses[]` (any of; `null` in the list is "not known"),
`keywords[]` (any of), `has_edit`, `described`.

## Variants (0.4.0)

An image has one or more variants (Capture One's, or SpektraLab's from `variant.create`), each with its own
rating, colour tag, keywords and edit. `images.list` returns one row per image with its present variants in
`variants[]`, ordered by `position`; `total` and every count are images.

- **The primary** is the image's first present variant by `position`. It gives the row's `rating` and
  `color_tag`, the `rating` sort, `images.lookup`'s `variant` and `meta.set {images}`'s target.
- **Filters**: `min_rating`, `max_rating`, `ratings[]`, `color_tags[]` and `keywords[]` (any of the words)
  are a variant's keys: an image matches when one of its present variants matches all of them together
  (4 stars, purple and "portrait" is one variant that is all three). An image with no present variant is
  judged as 0 stars, no tag and no keyword, as before. `has_edit` tests any variant's edit, as in 0.3.x.
  A smart album's criteria are the same filter.
- **Facets**: `rating`, `color_tag` and `keyword` count an image once under each value one of its present
  variants has; under the other variant keys' filter, only the variants matching it count (with purple
  ticked, the rating facet counts purple variants' stars).
- **Positions** are not renumbered when a variant is deleted: the others keep their numbers and order, the
  next one becomes the primary (Capture One's behaviour), and a gap can appear (`1, 3`). Show a variant's
  ordinal in `variants[]` ("2 / 3"), not its `position`, and key it by `uuid`. `variant.create` takes one past
  the highest position left.
- **A copy**: a copied variant SpektraLab deleted stays deleted at `capture_one.update`
  (`variants.deleted_in_spektralab`), as an album does.
- **Reserved**: `variant.move {variant, position}` (promote/demote) is not implemented; nothing above relies
  on positions being 1..n, so it may renumber.

## Watched folders (0.2.0)

A SpektraLab catalog or session can reference a folder and keep it in step: `folders.add` adds every
picture under it by reference (RAW and raster files; hidden files, `skip` names and other libraries'
packages are not walked), and each `folders.sync` compares the folder with the library:

- a file the library has, still there: unchanged (its size updated if it changed);
- a new file whose name and size are those of exactly one file that went: **moved**, the row follows it,
  so its variants, ratings, albums and edit stay with it;
- any other new file: added, by reference, undescribed (`described: false`) until the app sends what its
  header says (`images.describe`); the helper never opens an image;
- a file that went: its row is marked `origin_state: "removed"` (hidden, kept with its edit), and is
  **restored** if the file comes back;
- a folder that is not there (an unplugged disk): `offline: true`, and nothing is marked.

`folders.sync` never writes a file. A session's own folder is synced the same way, with every watched
folder, when no `folder` is named.

## System Trash

`images.trash` and Put Back change only a flag. Obtain explicit confirmation of the affected
originals before calling `images.move_to_system_trash`. Referenced files can live outside the
library. The helper uses the stored location as the only source of paths and checks the supplied
path for equality. Conflicting paths for one UUID invalidate the whole request. Exact duplicates
count once. A Capture One mirror returns a top-level `read_only` error. Schema 3 returns
`unsupported` until the user authorizes an upgrade.

For each UUID, a write transaction checks membership and file identity again, uses Foundation to
move the photo to macOS Trash, then removes the image, variants, edits, memberships and any newly
empty local import batches. There is no permanent-delete fallback. The caller must inspect
`refused`, even on a successful response. `removed` counts committed record removals only.
`files_moved` is true if at least one move succeeded or needs inspection.

| Refusal | What remains |
|---|---|
| `not_found`, `not_trashed` | The row is absent or outside Trash. No move was attempted. |
| `read_only` | References to Capture One, paths inside its packages or session folders, and paths already in system Trash stay protected. |
| `changed`, `unavailable`, `identity_unavailable` | The path or identity changed, the photo is unavailable or the original identity was never recorded. The row stays. |
| `trash_failed` | macOS refused the move. The row stays. |
| `record_failed` | A database error rolled back the change. The file was restored at its original path. |
| `check_trash` | The move could not be verified or safely reversed. Inspect macOS Trash and the original folder. The row stays and an existing file is never overwritten. |

Filesystem moves and SQLite commits are separate. After an interrupted operation, check the original
path and macOS Trash before retrying. Restoring a photo in Finder after a successful deletion does
not recover its deleted library metadata.

## Independent copies

Choose a new destination with an existing parent outside Capture One and macOS Trash.
For a catalog pass the package or database as `source` and a new `.spkcatalog` as `path`.
The catalog snapshot carries variants and albums. An optional matching mirror also carries local
ratings and edits. Photos are copied into `Originals/<location ID>` in the new catalog.

For a session, pass its root directory containing a `.cosessiondb` and the open SpektraLab catalog
handle watching that directory as `mirror`. The helper snapshots that index, refreshes only the
copy and builds a new session folder at `path`. It preserves indexed photo subfolders, local edits
and ratings. Photos under `Trash/` remain in SpektraLab Trash. Capture One's session database,
adjustments and previews are excluded.

The destination is installed only after the photos have independent identities. Offline originals
and conflicts can prevent the copy. A successful copy has `copied_from: null` and cannot be updated
from Capture One. Use `capture_one.copy` for the existing reference-based catalog workflow.

## Copies (0.3.0)

`capture_one.copy` makes a new SpektraLab catalog out of a Capture One catalog, read through the same
verified snapshot as `capture_one.link`. Unlike a mirror it is an ordinary SpektraLab library (`origin
{kind: "none"}`): every row is `origin: "local"` and editable (albums renamed, images added, folders
watched), and the values copied (rating, colour tag, trashed) are SpektraLab's own, not overrides.

- **What it holds**: images and variants with their files by reference (absolute folders as Capture One
  names them; images inside the Capture One package resolve inside it, wherever `copied_from.path` says
  it now is), capture time, camera, lens, exposure, size, GPS, keywords, the folder tree (dangling parents
  repaired as a sync repairs them), projects, groups and albums with their memberships, smart albums with
  Capture One's criteria (`supported: false` until given SpektraLab criteria). Capture One's root, All
  Images, Recent Imports, Trash and In Catalog become the copy's own fixed rows; its import albums are
  albums under the copy's Recent Imports with their `created_at`; Recent Captures is a `recent_captures`
  row under the root. A collection directly under Capture One's root is top level (`parent: null`), as
  SpektraLab's own albums are. Image, variant and collection uuids are Capture One's.
- **Updates: SpektraLab wins.** The copy keeps, per row, what Capture One had at the copy or the last
  update (the baseline). On `capture_one.update`, a value Capture One changed is applied only where the
  copy still holds the baseline; where SpektraLab changed it too, SpektraLab's stays (`conflicts_kept`).
  Either way the baseline becomes Capture One's new value. Fields: an image's folder, file name and
  metadata, and its trash flag; a variant's position, rating, colour tag and keywords; a collection's name,
  kind, position, parent, folder and criteria; a location's root and path; a keyword's name and parent.
  A variant's Capture One metadata, geometry and `adjusted` simply follow Capture One.
- **Membership**: Capture One's new memberships are added. One Capture One removed is removed only if the
  copy's album still holds exactly what Capture One's held at the baseline.
- **Gone from Capture One**: marked `origin_state: "removed"` (hidden, readable by `image.get`), never
  deleted, and present again if Capture One's row returns. Memberships of a gone album or image are kept.
- **SpektraLab's rows** (added after the copy) are never touched. A copied row SpektraLab deleted (an
  album) stays deleted (`deleted_in_spektralab`).

