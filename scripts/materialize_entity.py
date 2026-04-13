#!/usr/bin/env python3

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path
from typing import Any

ENTITY_ID_RE = re.compile(r"^[PQ][1-9][0-9]*$")
TEXT_DATATYPES = {
    "commonsMedia",
    "external-id",
    "geo-shape",
    "math",
    "musical-notation",
    "string",
    "tabular-data",
    "url",
}


class MaterializeError(Exception):
    exit_code = 1


class EntityNotFound(MaterializeError):
    exit_code = 2


def fetch_bytes(url: str, user_agent: str, *, max_retries: int = 3) -> bytes:
    """Fetch URL bytes, retrying on transient 5xx and network errors."""
    request = urllib.request.Request(url, headers={"User-Agent": user_agent, "Accept": "*/*"})
    last_exc: Exception | None = None
    for attempt in range(max_retries):
        if attempt > 0:
            time.sleep(2 ** (attempt - 1))  # 1 s, then 2 s
        try:
            with urllib.request.urlopen(request, timeout=30) as response:
                return response.read()
        except urllib.error.HTTPError as exc:
            if exc.code == 404:
                raise EntityNotFound(f"entity fetch returned 404: {url}") from exc
            if exc.code < 500:
                # 4xx errors (other than 404) are not transient; don't retry.
                raise MaterializeError(f"http error {exc.code} while fetching {url}") from exc
            last_exc = exc
        except urllib.error.URLError as exc:
            last_exc = exc
    raise MaterializeError(
        f"failed to fetch {url} after {max_retries} attempts: {last_exc}"
    ) from last_exc


def write_text(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def write_json(path: Path, payload: Any) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(payload, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def write_bytes(path: Path, payload: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(payload)


def rel_symlink(src_parent: Path, target: Path) -> str:
    return os.path.relpath(target, start=src_parent)


def create_symlink(path: Path, target: Path) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.symlink_to(rel_symlink(path.parent, target))


def statement_dir_name(statement: dict[str, Any], index: int) -> str:
    statement_id = statement.get("id")
    if isinstance(statement_id, str) and statement_id:
        return statement_id.replace("/", "_")
    return f"statement-{index:06d}"


def classify_snak(snak: dict[str, Any]) -> tuple[str, Any]:
    snaktype = snak.get("snaktype", "value")
    datatype = snak.get("datatype")

    if snaktype != "value":
        return (
            "json",
            {
                "snaktype": snaktype,
                "datatype": datatype,
            },
        )

    datavalue = snak.get("datavalue") or {}
    value_type = datavalue.get("type")
    value = datavalue.get("value")

    if value_type == "wikibase-entityid" and isinstance(value, dict) and isinstance(value.get("id"), str):
        return ("entity", value["id"])

    if datatype in TEXT_DATATYPES or isinstance(value, str):
        return ("text", f"{value}\n")

    return (
        "json",
        {
            "snaktype": snaktype,
            "datatype": datatype,
            "type": value_type,
            "value": value,
        },
    )


def best_rank_statements(statements: list[dict[str, Any]]) -> list[dict[str, Any]]:
    preferred = [statement for statement in statements if statement.get("rank") == "preferred"]
    if preferred:
        return preferred
    return [statement for statement in statements if statement.get("rank") != "deprecated"]


def paged_parent(root: Path, index: int, total: int, page_size: int) -> Path:
    if total <= page_size:
        return root
    page_dir = root / "pages" / f"{index // page_size:04d}"
    page_dir.mkdir(parents=True, exist_ok=True)
    return page_dir


def initialize_sequence_dir(root: Path, count: int, page_size: int) -> None:
    root.mkdir(parents=True, exist_ok=True)
    write_text(root / "count.txt", f"{count}\n")
    if count > page_size:
        write_text(root / "page-size.txt", f"{page_size}\n")


def write_property_anchor(property_dir: Path, backing_root: Path, property_id: str) -> None:
    create_symlink(property_dir / "property", backing_root / "entities" / property_id)


def write_named_value(value_root: Path, stem: str, snak: dict[str, Any], backing_root: Path) -> None:
    kind, payload = classify_snak(snak)
    if kind == "entity":
        create_symlink(value_root / stem, backing_root / "entities" / payload)
        return
    if kind == "text":
        write_text(value_root / f"{stem}.txt", payload)
        return
    write_json(value_root / f"{stem}.json", payload)


def write_value_sequence(values_root: Path, snaks: list[dict[str, Any]], page_size: int, backing_root: Path) -> None:
    initialize_sequence_dir(values_root, len(snaks), page_size)
    for index, snak in enumerate(snaks):
        stem = f"{index:06d}"
        parent = paged_parent(values_root, index, len(snaks), page_size)
        write_named_value(parent, stem, snak, backing_root)


def materialize_truthy(entity_root: Path, backing_root: Path, claims: dict[str, Any], page_size: int) -> None:
    truthy_root = entity_root / "truthy" / "by-property"
    truthy_root.mkdir(parents=True, exist_ok=True)

    for property_id in sorted(claims):
        statements = claims[property_id]
        if not isinstance(statements, list):
            continue
        truthy_statements = best_rank_statements(statements)
        if not truthy_statements:
            continue

        property_root = truthy_root / property_id
        property_root.mkdir(parents=True, exist_ok=True)
        write_property_anchor(property_root, backing_root, property_id)
        write_value_sequence(
            property_root / "values",
            [statement.get("mainsnak", {}) for statement in truthy_statements],
            page_size,
            backing_root,
        )


def materialize_references(statement_root: Path, backing_root: Path, references: list[dict[str, Any]], page_size: int) -> None:
    refs_root = statement_root / "references"
    refs_root.mkdir(parents=True, exist_ok=True)

    for ref_index, reference in enumerate(references):
        ref_root = refs_root / f"{ref_index:06d}"
        ref_root.mkdir(parents=True, exist_ok=True)

        if isinstance(reference.get("hash"), str):
            write_text(ref_root / "hash.txt", f"{reference['hash']}\n")

        by_property = ref_root / "by-property"
        by_property.mkdir(parents=True, exist_ok=True)
        snaks = reference.get("snaks") or {}
        for property_id in sorted(snaks):
            property_root = by_property / property_id
            property_root.mkdir(parents=True, exist_ok=True)
            write_property_anchor(property_root, backing_root, property_id)
            write_value_sequence(property_root / "values", snaks[property_id], page_size, backing_root)


def materialize_qualifiers(statement_root: Path, backing_root: Path, qualifiers: dict[str, Any], page_size: int) -> None:
    quals_root = statement_root / "qualifiers"
    quals_root.mkdir(parents=True, exist_ok=True)

    for property_id in sorted(qualifiers):
        property_root = quals_root / property_id
        property_root.mkdir(parents=True, exist_ok=True)
        write_property_anchor(property_root, backing_root, property_id)
        write_value_sequence(property_root / "values", qualifiers[property_id], page_size, backing_root)


def materialize_full(entity_root: Path, backing_root: Path, claims: dict[str, Any], page_size: int) -> None:
    full_root = entity_root / "full" / "by-property"
    full_root.mkdir(parents=True, exist_ok=True)

    for property_id in sorted(claims):
        statements = claims[property_id]
        if not isinstance(statements, list):
            continue

        property_root = full_root / property_id
        statements_root = property_root / "statements"
        property_root.mkdir(parents=True, exist_ok=True)
        write_property_anchor(property_root, backing_root, property_id)
        initialize_sequence_dir(statements_root, len(statements), page_size)

        for index, statement in enumerate(statements):
            parent = paged_parent(statements_root, index, len(statements), page_size)
            statement_root = parent / statement_dir_name(statement, index)
            statement_root.mkdir(parents=True, exist_ok=True)
            write_text(statement_root / "rank.txt", f"{statement.get('rank', 'normal')}\n")

            mainsnak_root = statement_root / "mainsnak"
            mainsnak_root.mkdir(parents=True, exist_ok=True)
            mainsnak = statement.get("mainsnak", {})
            if mainsnak.get("datatype") is not None:
                write_text(mainsnak_root / "datatype.txt", f"{mainsnak['datatype']}\n")
            write_text(mainsnak_root / "snaktype.txt", f"{mainsnak.get('snaktype', 'value')}\n")
            write_named_value(mainsnak_root, "value", mainsnak, backing_root)

            qualifiers = statement.get("qualifiers") or {}
            if qualifiers:
                materialize_qualifiers(statement_root, backing_root, qualifiers, page_size)

            references = statement.get("references") or []
            if references:
                materialize_references(statement_root, backing_root, references, page_size)


def load_index_records(index_path: Path, entity_id: str) -> list[dict[str, Any]]:
    if not index_path.exists():
        return []

    if index_path.is_file():
        return parse_index_file(index_path, entity_id)

    candidates = [
        index_path / f"{entity_id}.jsonl",
        index_path / f"{entity_id}.json",
        index_path / entity_id[0] / f"{entity_id}.jsonl",
        index_path / entity_id[0] / f"{entity_id}.json",
        index_path / entity_id[:2] / f"{entity_id}.jsonl",
        index_path / entity_id[:2] / f"{entity_id}.json",
    ]
    for candidate in candidates:
        if candidate.is_file():
            return parse_index_file(candidate, entity_id)
    return []


def parse_index_file(path: Path, entity_id: str) -> list[dict[str, Any]]:
    if path.suffix == ".jsonl":
        records = []
        with path.open(encoding="utf-8") as stream:
            for line in stream:
                stripped = line.strip()
                if not stripped:
                    continue
                record = json.loads(stripped)
                if "target" not in record:
                    record["target"] = entity_id
                records.append(record)
        return records

    payload = json.loads(path.read_text(encoding="utf-8"))
    if isinstance(payload, list):
        records = payload
    elif isinstance(payload, dict) and isinstance(payload.get("edges"), list):
        records = payload["edges"]
    else:
        return []

    normalized = []
    for record in records:
        if "target" not in record:
            record = dict(record)
            record["target"] = entity_id
        normalized.append(record)
    return normalized


def materialize_incoming(entity_root: Path, backing_root: Path, entity_id: str, incoming_index: str | None, page_size: int) -> None:
    incoming_root = entity_root / "incoming" / "by-property"
    incoming_root.mkdir(parents=True, exist_ok=True)

    if incoming_index is None:
        return

    grouped: dict[str, list[str]] = {}
    seen: set[tuple[str, str]] = set()

    for record in load_index_records(Path(incoming_index), entity_id):
        if record.get("target") != entity_id:
            continue
        source = record.get("source")
        property_id = record.get("property")
        if not isinstance(source, str) or not isinstance(property_id, str):
            continue
        if not ENTITY_ID_RE.match(property_id):
            continue
        if not ENTITY_ID_RE.match(source):
            continue
        key = (property_id, source)
        if key in seen:
            continue
        seen.add(key)
        grouped.setdefault(property_id, []).append(source)

    for property_id in sorted(grouped):
        property_root = incoming_root / property_id
        values_root = property_root / "values"
        property_root.mkdir(parents=True, exist_ok=True)
        write_property_anchor(property_root, backing_root, property_id)
        initialize_sequence_dir(values_root, len(grouped[property_id]), page_size)
        for index, source_entity in enumerate(grouped[property_id]):
            parent = paged_parent(values_root, index, len(grouped[property_id]), page_size)
            create_symlink(parent / f"{index:06d}", backing_root / "entities" / source_entity)


def materialize_text_map(root: Path, values: dict[str, Any], suffix: str = ".txt") -> None:
    root.mkdir(parents=True, exist_ok=True)
    for key in sorted(values):
        entry = values[key]
        if isinstance(entry, dict) and isinstance(entry.get("value"), str):
            write_text(root / f"{key}{suffix}", entry["value"] + "\n")


def materialize_aliases(entity_root: Path, aliases: dict[str, Any], page_size: int) -> None:
    aliases_root = entity_root / "aliases"
    aliases_root.mkdir(parents=True, exist_ok=True)

    for language in sorted(aliases):
        language_root = aliases_root / language
        valid_values = [
            entry["value"]
            for entry in aliases[language]
            if isinstance(entry, dict) and isinstance(entry.get("value"), str)
        ]
        initialize_sequence_dir(language_root, len(valid_values), page_size)
        for index, value in enumerate(valid_values):
            parent = paged_parent(language_root, index, len(valid_values), page_size)
            write_text(parent / f"{index:06d}.txt", value + "\n")


def finalize_permissions(root: Path) -> None:
    for current_root, dir_names, file_names in os.walk(root):
        current_path = Path(current_root)
        os.chmod(current_path, 0o555)
        for file_name in file_names:
            file_path = current_path / file_name
            if file_path.is_symlink():
                continue
            os.chmod(file_path, 0o444)
        for dir_name in dir_names:
            dir_path = current_path / dir_name
            if dir_path.is_symlink():
                continue
            os.chmod(dir_path, 0o555)


def fetch_entity_payload(entity_id: str, revision_pin: str | None, user_agent: str) -> tuple[bytes, bytes, dict[str, Any], str | None]:
    json_query = {}
    if revision_pin:
        json_query["revision"] = revision_pin
    json_url = f"https://www.wikidata.org/wiki/Special:EntityData/{entity_id}.json"
    if json_query:
        json_url += "?" + urllib.parse.urlencode(json_query)

    raw_json = fetch_bytes(json_url, user_agent)
    payload = json.loads(raw_json.decode("utf-8"))
    entity = (payload.get("entities") or {}).get(entity_id)
    if not isinstance(entity, dict) or "missing" in entity:
        raise EntityNotFound(f"entity {entity_id} not found")

    resolved_revision = revision_pin
    if resolved_revision is None and entity.get("lastrevid") is not None:
        resolved_revision = str(entity["lastrevid"])

    # Pin the TTL fetch to the same revision derived from the JSON so both
    # raw files are consistent even if the entity is updated between the
    # two requests.
    ttl_query = {"flavor": "dump"}
    if resolved_revision is not None:
        ttl_query["revision"] = resolved_revision
    ttl_url = f"https://www.wikidata.org/wiki/Special:EntityData/{entity_id}.ttl?{urllib.parse.urlencode(ttl_query)}"
    raw_ttl = fetch_bytes(ttl_url, user_agent)
    return raw_json, raw_ttl, entity, resolved_revision


def build_entity_tree(
    temp_root: Path,
    backing_root: Path,
    entity_id: str,
    entity: dict[str, Any],
    raw_json: bytes,
    raw_ttl: bytes,
    resolved_revision: str | None,
    incoming_index: str | None,
    page_size: int,
) -> None:
    write_text(temp_root / "id.txt", f"{entity_id}\n")
    write_text(temp_root / "type.txt", f"{entity.get('type', 'unknown')}\n")
    if entity.get("modified") is not None:
        write_text(temp_root / "modified.txt", f"{entity['modified']}\n")
    if resolved_revision is not None:
        write_text(temp_root / "revision.txt", f"{resolved_revision}\n")

    write_bytes(temp_root / "raw.json", raw_json)
    write_bytes(temp_root / "raw.ttl", raw_ttl)

    labels = entity.get("labels") or {}
    descriptions = entity.get("descriptions") or {}
    aliases = entity.get("aliases") or {}
    claims = entity.get("claims") or {}

    materialize_text_map(temp_root / "labels", labels)
    materialize_text_map(temp_root / "descriptions", descriptions)
    materialize_aliases(temp_root, aliases, page_size)
    materialize_truthy(temp_root, backing_root, claims, page_size)
    materialize_full(temp_root, backing_root, claims, page_size)
    materialize_incoming(temp_root, backing_root, entity_id, incoming_index, page_size)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Materialize a Wikidata entity into a wd-fuse backing tree.")
    parser.add_argument("--backing-root", required=True)
    parser.add_argument("--entity-id", required=True)
    parser.add_argument("--incoming-index")
    parser.add_argument("--revision-pin")
    parser.add_argument("--page-size", type=int, default=256)
    parser.add_argument("--user-agent", required=True)
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    entity_id = args.entity_id.upper()

    if not ENTITY_ID_RE.match(entity_id):
        print(f"unsupported entity id: {entity_id}", file=sys.stderr)
        return 2
    if args.page_size <= 0:
        print("--page-size must be greater than zero", file=sys.stderr)
        return 1

    backing_root = Path(args.backing_root).resolve()
    entity_root = backing_root / "entities" / entity_id

    if entity_root.exists():
        return 0

    try:
        raw_json, raw_ttl, entity, resolved_revision = fetch_entity_payload(
            entity_id, args.revision_pin, args.user_agent
        )
        entity_root.parent.mkdir(parents=True, exist_ok=True)
        temp_root = Path(tempfile.mkdtemp(prefix=f"{entity_id}.tmp.", dir=str(entity_root.parent)))
        try:
            build_entity_tree(
                temp_root=temp_root,
                backing_root=backing_root,
                entity_id=entity_id,
                entity=entity,
                raw_json=raw_json,
                raw_ttl=raw_ttl,
                resolved_revision=resolved_revision,
                incoming_index=args.incoming_index,
                page_size=args.page_size,
            )
            finalize_permissions(temp_root)
            try:
                temp_root.rename(entity_root)
            except FileExistsError:
                pass
            temp_root = entity_root
            print(f"materialized {entity_id} (revision {resolved_revision})", file=sys.stderr)
        finally:
            if temp_root.exists() and temp_root != entity_root:
                shutil.rmtree(temp_root, ignore_errors=True)
    except MaterializeError as exc:
        print(str(exc), file=sys.stderr)
        return exc.exit_code

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
