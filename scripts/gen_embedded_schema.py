#!/usr/bin/env python3
"""Generate the embedded (no-std) compile-time schema catalog header.

Port of `generate_embedded_schema` in upstream build.rs. Upstream writes
`EMBEDDED_SCHEMA_ENDPOINTS` / `EMBEDDED_SCHEMA_TYPES` into OUT_DIR for
`not(feature = "std")` builds; this writes the same tables as a C++ header
defining `kEmbeddedSchemaEndpoints` / `kEmbeddedSchemaTypes`, which
src/config/embedded_register.cpp includes inside namespace
`sedsnet::config::embedded` (so the header opens no namespace and includes
nothing).

Same ordering (by resolved id; ids are asserted unique), ids, metadata and
validation failures as build.rs: every upstream panic or assert is a
non-zero exit with the upstream message. A missing schema file produces an
empty catalog, as upstream does.

Usage: gen_embedded_schema.py <schema.json> <output.hpp>
Standard library only.
"""

import json
import os
import sys

# --- src/schema_identity.rs -------------------------------------------------

ENDPOINT_PROTOCOL = {"SEDSNET_TIME_SYNC": 200, "SEDSNET_DISCOVERY": 201, "SEDSNET_ERROR": 202}
TYPE_PROTOCOL = {
    name: index
    for index, name in enumerate(
        [
            "SEDSNET_ERROR",
            "SEDSNET_RELIABLE_ACK",
            "SEDSNET_RELIABLE_PACKET_REQUEST",
            "SEDSNET_RELIABLE_PARTIAL_ACK",
            "SEDSNET_TIME_SYNC_ANNOUNCE",
            "SEDSNET_TIME_SYNC_REQUEST",
            "SEDSNET_TIME_SYNC_RESPONSE",
            "SEDSNET_DISCOVERY_ANNOUNCE",
            "SEDSNET_DISCOVERY_TIMESYNC_SOURCES",
            "SEDSNET_DISCOVERY_TOPOLOGY",
            "SEDSNET_DISCOVERY_SCHEMA",
            "SEDSNET_DISCOVERY_TOPOLOGY_REQUEST",
            "SEDSNET_DISCOVERY_SCHEMA_REQUEST",
            "SEDSNET_MANAGED_VARIABLE_REQUEST",
            "SEDSNET_MANAGED_VARIABLE_VALUE",
            "SEDSNET_DISCOVERY_LEAVE",
            "SEDSNET_DISCOVERY_LINK_CAPABILITIES",
            "SEDSNET_DISCOVERY_ADDRESS",
            "SEDSNET_P2P_MESSAGE",
        ]
    )
}


def name_id(name, namespace):
    value = 0x811C9DC5 ^ namespace
    for byte in name.encode("utf-8"):
        value = ((value ^ byte) * 0x01000193) & 0xFFFFFFFF
    return 0x10000 | (value & 0x0FFFFFFF)


def endpoint_id(name):
    return ENDPOINT_PROTOCOL.get(name, name_id(name, 0x4550))


def type_id(name):
    return TYPE_PROTOCOL.get(name, name_id(name, 0x5459))


def resolve(name, explicit, endpoint):
    default = endpoint_id(name) if endpoint else type_id(name)
    protocol_name = (200 <= default <= 202) if endpoint else default <= 18
    if not name:
        raise SchemaError("schema name must not be empty")
    ident = default if explicit is None else explicit
    protocol_id = (200 <= ident <= 202) if endpoint else ident <= 18
    if (protocol_name and ident != default) or (protocol_id and (not protocol_name or ident != default)):
        raise SchemaError("schema ID conflicts with a reserved SEDSNET protocol identity")
    return ident


# --- serde_json::Value accessors ---------------------------------------------


class SchemaError(Exception):
    pass


def index(value, key):
    """`value[key]`: Null (None) unless `value` is an object holding `key`."""
    return value.get(key) if isinstance(value, dict) else None


def as_str(value):
    return value if isinstance(value, str) else None


def as_bool(value):
    return value if isinstance(value, bool) else None


def as_u64(value):
    if isinstance(value, int) and not isinstance(value, bool) and 0 <= value <= 0xFFFFFFFFFFFFFFFF:
        return value
    return None


def required_str(value, key):
    text = as_str(index(value, key))
    if text is None:
        raise SchemaError(f"schema field `{key}` must be a string")
    return text


def schema_id(value, endpoint):
    name = required_str(value, "name")
    explicit = value.get("id")
    if explicit is not None:
        explicit = as_u64(explicit)
        if explicit is None or explicit > 0xFFFFFFFF:
            raise SchemaError("schema id must be a u32 integer")
    try:
        return resolve(name, explicit, endpoint)
    except SchemaError as error:
        raise SchemaError(f"{name}: {error}") from None


def load_json(path):
    def reject_constant(token):
        raise SchemaError(f"parse telemetry_config.json: invalid number `{token}`")

    def parse_int(token):
        # serde_json reads "-0" as the float -0.0 (so as_u64 is None).
        number = int(token)
        return -0.0 if number == 0 and token.startswith("-") else number

    with open(path, "rb") as handle:
        data = handle.read()
    try:
        text = data.decode("utf-8")
        value = json.loads(text, parse_constant=reject_constant, parse_int=parse_int)
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise SchemaError(f"parse telemetry_config.json: {error}") from None
    # serde_json rejects unpaired surrogate escapes; Python keeps them.
    stack = [value]
    while stack:
        item = stack.pop()
        if isinstance(item, str):
            try:
                item.encode("utf-8")
            except UnicodeEncodeError:
                raise SchemaError("parse telemetry_config.json: lone surrogate in string") from None
        elif isinstance(item, dict):
            stack.extend(item.keys())
            stack.extend(item.values())
        elif isinstance(item, list):
            stack.extend(item)
    return value


# --- C++ emission -------------------------------------------------------------


def cpp_string(text):
    """`std::string_view` over the UTF-8 bytes of `text` (NULs included)."""
    raw = text.encode("utf-8")
    out = []
    for byte in raw:
        char = chr(byte)
        if char in "\\\"":
            out.append("\\" + char)
        elif 0x20 <= byte < 0x7F and char != "?":
            out.append(char)
        else:
            # Fixed-width octal never swallows a following digit.
            out.append(f"\\{byte:03o}")
    return f'std::string_view("{"".join(out)}", {len(raw)})'


CLASSES = {"Data": "Data", "Error": "Error", "Warning": "Warning"}
DATA_TYPES = [
    "Float64", "Float32", "UInt8", "UInt16", "UInt32", "UInt64", "UInt128", "Int8",
    "Int16", "Int32", "Int64", "Int128", "Bool", "String", "Binary", "NoData",
]
RELIABLE = {"Off": "None", "Ordered": "Ordered", "Unordered": "Unordered"}
E2E = {
    "PreferOff": "PreferOff", "prefer_off": "PreferOff", "off": "PreferOff", "false": "PreferOff",
    "PreferOn": "PreferOn", "prefer_on": "PreferOn", "preferred": "PreferOn", "true": "PreferOn",
    "RequireOn": "RequireOn", "require_on": "RequireOn", "required": "RequireOn",
}

HEADER = (
    "// Generated by scripts/gen_embedded_schema.py (port of upstream build.rs\n"
    "// generate_embedded_schema). Static metadata stays in flash on no-std targets.\n"
    "// Included by src/config/embedded_register.cpp inside namespace\n"
    "// sedsnet::config::embedded. Do not edit.\n"
)


def generate(schema_path):
    out = [HEADER]
    if not os.path.isfile(schema_path):
        out.append("constexpr std::span<const EndpointDefinition> kEmbeddedSchemaEndpoints{};\n")
        out.append("constexpr std::span<const DataTypeDefinition> kEmbeddedSchemaTypes{};\n")
        return "".join(out)

    schema = load_json(schema_path)
    endpoints = index(schema, "endpoints")
    if not isinstance(endpoints, list):
        raise SchemaError("schema endpoints must be an array")
    types = index(schema, "types")
    if not isinstance(types, list):
        raise SchemaError("schema types must be an array")

    # sort_unstable_by_key: keys are evaluated for every element (all endpoint
    # keys, then all type keys) before any collision check. The identity
    # asserts below reject duplicate ids, so a stable sort gives the same order.
    endpoints = [(schema_id(value, True), value) for value in endpoints]
    types = [(schema_id(value, False), value) for value in types]
    endpoints.sort(key=lambda pair: pair[0])
    types.sort(key=lambda pair: pair[0])

    endpoint_ids = {}
    endpoint_identity_names = {}
    type_identity_names = {}

    rows = []
    for ident, endpoint in endpoints:
        name = required_str(endpoint, "name")
        if any(known == name and known_id != ident for known_id, known in endpoint_identity_names.items()):
            raise SchemaError("endpoint name collision")
        if ident in endpoint_identity_names:
            raise SchemaError("endpoint identity collision")
        endpoint_identity_names[ident] = name
        rust_name = as_str(index(endpoint, "rust"))
        if rust_name is None:
            rust_name = name
        link_local = bool(as_bool(index(endpoint, "link_local_only"))) or as_str(
            index(endpoint, "broadcast_mode")
        ) == "Never"
        for alias in (rust_name, name):
            previous = endpoint_ids.get(alias)
            endpoint_ids[alias] = ident
            if previous is not None and previous != ident:
                raise SchemaError(
                    "assertion `left == right` failed: endpoint alias collision\n"
                    f"  left: {previous}\n right: {ident}"
                )
        rows.append(
            f"    {{DataEndpoint({ident}u), {cpp_string(name)}, std::string_view(), "
            f"{'true' if link_local else 'false'}}},\n"
        )
    if rows:
        out.append("constexpr EndpointDefinition kEmbeddedSchemaEndpoints[] = {\n")
        out.extend(rows)
        out.append("};\n")
    else:
        out.append("constexpr std::span<const EndpointDefinition> kEmbeddedSchemaEndpoints{};\n")

    endpoint_lists = []
    rows = []
    for ident, ty in types:
        name = required_str(ty, "name")
        if any(known == name and known_id != ident for known_id, known in type_identity_names.items()):
            raise SchemaError("type name collision")
        if ident in type_identity_names:
            raise SchemaError("type identity collision")
        type_identity_names[ident] = name

        message_class = required_str(ty, "class")
        if message_class not in CLASSES:
            raise SchemaError(f"unsupported message class `{message_class}`")
        element = index(ty, "element")
        data_type = required_str(element, "data_type")
        if data_type not in DATA_TYPES:
            raise SchemaError(f"unsupported message data type `{data_type}`")
        kind = required_str(element, "kind")
        cls = f"MessageClass::{CLASSES[message_class]}"
        mdt = f"MessageDataType::{data_type}"
        if kind == "Static":
            count = as_u64(index(element, "count"))
            if count is None:
                count = 1
            element_expr = f"MessageElement::Static({count}ull, {mdt}, {cls})"
            if count > 0xFFFFFFFF:
                # Rust's usize literal would not compile on a 32-bit target.
                endpoint_lists.append(
                    f"static_assert({count}ull <= static_cast<size_t>(-1), "
                    f"\"element count of type {ident} does not fit usize\");\n"
                )
        elif kind == "Dynamic":
            element_expr = f"MessageElement::Dynamic({mdt}, {cls})"
        else:
            raise SchemaError(f"unsupported message element kind `{kind}`")
        if "reliable_mode" in ty:
            raise SchemaError("use a single reliable field")
        reliable = required_str(ty, "reliable")
        if reliable not in RELIABLE:
            raise SchemaError(f"unsupported reliability `{reliable}`")
        e2e = as_str(index(ty, "e2e_encryption"))
        if e2e is None:
            e2e = "PreferOff"
        if e2e not in E2E:
            raise SchemaError(f"unsupported e2e encryption policy `{e2e}`")
        names = index(ty, "endpoints")
        if not isinstance(names, list):
            raise SchemaError("type endpoints must be an array")
        endpoint_values = []
        for entry in names:
            if not isinstance(entry, str):
                raise SchemaError("type endpoint must be a string")
            endpoint_values.append(endpoint_ids[entry] if entry in endpoint_ids else endpoint_id(entry))
        priority = as_u64(index(ty, "priority"))
        if priority is None:
            priority = 0
        if priority > 0xFF:
            # Rust rejects the out-of-range u8 literal at compile time.
            raise SchemaError(f"literal out of range for `u8`: priority {priority} of `{name}`")
        if endpoint_values:
            list_name = f"kEmbeddedSchemaTypeEndpoints{len(rows)}"
            values = ", ".join(f"DataEndpoint({value}u)" for value in endpoint_values)
            endpoint_lists.append(f"constexpr DataEndpoint {list_name}[] = {{{values}}};\n")
            endpoints_expr = list_name
        else:
            endpoints_expr = "std::span<const DataEndpoint>()"
        rows.append(
            f"    {{DataType({ident}u), {cpp_string(name)}, std::string_view(), {element_expr}, "
            f"{endpoints_expr}, ReliableMode::{RELIABLE[reliable]}, {priority}, "
            f"E2eEncryptionPolicy::{E2E[e2e]}}},\n"
        )
    out.extend(endpoint_lists)
    if rows:
        out.append("constexpr DataTypeDefinition kEmbeddedSchemaTypes[] = {\n")
        out.extend(rows)
        out.append("};\n")
    else:
        out.append("constexpr std::span<const DataTypeDefinition> kEmbeddedSchemaTypes{};\n")
    return "".join(out)


def main(argv):
    if len(argv) != 3:
        sys.stderr.write("usage: gen_embedded_schema.py <schema.json> <output.hpp>\n")
        return 2
    schema_path, output_path = argv[1], argv[2]
    try:
        text = generate(schema_path)
    except SchemaError as error:
        sys.stderr.write(f"gen_embedded_schema.py: {schema_path}: {error}\n")
        return 1
    with open(output_path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
