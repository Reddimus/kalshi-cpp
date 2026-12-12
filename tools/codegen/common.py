"""Naming, documentation, and emission helpers shared by the REST and WebSocket generators."""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
import textwrap
from dataclasses import dataclass, field
from pathlib import Path

def load_contract_yaml(text: str) -> dict:
    """Use YAML 1.2 boolean spelling; market sides yes/no stay strings."""
    import yaml

    class ContractLoader(yaml.SafeLoader):
        pass

    ContractLoader.yaml_implicit_resolvers = {
        key: [(tag, pattern) for tag, pattern in rules if tag != "tag:yaml.org,2002:bool"]
        for key, rules in yaml.SafeLoader.yaml_implicit_resolvers.items()
    }
    ContractLoader.add_implicit_resolver(
        "tag:yaml.org,2002:bool", re.compile(r"^(?:true|false)$", re.IGNORECASE), list("tTfF")
    )
    return yaml.load(text, Loader=ContractLoader)


ROOT = Path(__file__).resolve().parents[2]

ACRONYMS = {"RFQs": "Rfqs", "RFQ": "Rfq", "FCM": "Fcm", "ID": "Id", "API": "Api", "MVE": "Mve"}

CPP_RESERVED = {
    "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand", "bitor", "bool", "break",
    "case", "catch", "char", "char8_t", "char16_t", "char32_t", "class", "compl", "concept",
    "const", "const_cast", "consteval", "constexpr", "constinit", "continue", "co_await",
    "co_return", "co_yield", "decltype", "default", "delete", "do", "double", "dynamic_cast",
    "else", "enum", "explicit", "export", "extern", "false", "float", "for", "friend", "goto",
    "if", "inline", "int", "long", "mutable", "namespace", "new", "noexcept", "not", "not_eq",
    "nullptr", "operator", "or", "or_eq", "private", "protected", "public", "register",
    "reinterpret_cast", "requires", "return", "short", "signed", "sizeof", "static",
    "static_assert", "static_cast", "struct", "switch", "template", "this", "thread_local",
    "throw", "true", "try", "typedef", "typeid", "typename", "union", "unsigned", "using",
    "virtual", "void", "volatile", "wchar_t", "while", "xor", "xor_eq",
}

# Schema keywords with no C++ mapping yet. Without this check they would
# become empty structs or RawJson, and no test would notice.
UNSUPPORTED_KEYWORDS = ("oneOf", "anyOf", "not", "discriminator")

# A server value spelled "unknown" shares the Unknown enumerator every enum has.
UNKNOWN_VALUE = "unknown"


def snake(name: str) -> str:
    for acronym, word in ACRONYMS.items():
        name = name.replace(acronym, word)
    return re.sub(r"(?<=[a-z0-9])(?=[A-Z])", "_", name).lower()


def pascal(name: str) -> str:
    parts = re.split(r"[^0-9A-Za-z]+", name)
    return "".join(part[:1].upper() + part[1:] for part in parts if part)


def enumerator(value: str | int) -> str:
    if type(value) is int:
        return f"V{value}"
    if value == "":
        return "Unset"  # e.g. a market result before settlement
    text = pascal(value.replace("::", "_"))
    return text if text and not text[0].isdigit() else "V" + text


def ref_name(ref: str) -> str:
    return ref.rsplit("/", 1)[-1]


DEPRECATED_ONLY = re.compile(r"deprecated[.:!]?", re.IGNORECASE)
ABBREVIATIONS = re.compile(r"(?:^|[\s(])(?:e\.g|i\.e|etc|vs|approx)\.$", re.IGNORECASE)


def mark_deprecated(description: str, deprecated: bool) -> str:
    """Says a field is deprecated when the spec marks it so but its description doesn't."""
    if not deprecated or re.search(r"deprecat", description, re.IGNORECASE):
        return description
    return f"Deprecated. {description}".rstrip()


def _sentence_end(text: str, start: int = 0) -> int | None:
    """Index just after the first sentence terminator at or after `start`."""
    fallback: int | None = None
    for match in re.finditer(r"[.!?](?=\s|$)", text[start:]):
        end = start + match.end()
        prefix = text[start:end]
        if ABBREVIATIONS.search(prefix):
            continue
        if prefix.count("(") > prefix.count(")"):
            if fallback is None:
                fallback = end
            continue
        return end
    return fallback


def _split_sentence(text: str) -> tuple[str, str]:
    """The first sentence of `text` and what follows it."""
    end = _sentence_end(text)
    if end is None:
        return text, ""
    return text[:end], text[end:].lstrip()


def first_sentence(text: str | None) -> str:
    if not text:
        return ""
    text = re.sub(r"\[([^\]]+)\]\([^)]+\)", r"\1", text)  # markdown links -> text
    text = re.sub(r"<[^>]+>", "", text)
    # A summary that introduces a list ends where the list starts.
    text = re.split(r":\s*\n\s*[-*] ", text, maxsplit=1)[0]
    # A blank line ends a sentence, even one without a terminator.
    paragraphs = [" ".join(part.split()) for part in re.split(r"\n\s*\n", text)]
    paragraphs = [part for part in paragraphs if part]
    if not paragraphs:
        return ""
    sentence, rest = _split_sentence(paragraphs[0])
    if DEPRECATED_ONLY.fullmatch(sentence):  # keep what to use instead
        if not rest and len(paragraphs) > 1:
            rest = paragraphs[1]
        sentence = f"{sentence} {_split_sentence(rest)[0]}".rstrip()
    if len(sentence) <= 300:
        return sentence
    cut = sentence[:297]
    if sentence[297] != " ":  # mid-word: back up to the last whole word
        cut = cut.rsplit(" ", 1)[0]
    if cut.count("`") % 2:  # never end inside a code span
        cut = cut[:cut.rindex("`")].rstrip() or cut.replace("`", "")
    return cut.rstrip() + "..."


def doc_lines(text: str, indent: str, width: int = 96) -> list[str]:
    sentence = first_sentence(text)
    if not sentence:
        return []
    # A line break inside "per-subtrader" would render as "per- subtrader".
    lines = textwrap.wrap(sentence, width - len(indent) - 4, break_on_hyphens=False)
    return [f"{indent}/// {line}" for line in lines]


@dataclass
class EnumType:
    name: str
    values: list[str | int]
    doc: str = ""

    @property
    def known(self) -> list[str | int]:
        """Values with their own enumerator; "unknown" maps to Unknown."""
        return [v for v in self.values if v != UNKNOWN_VALUE]


@dataclass
class Member:
    json_name: str
    cpp_type: str
    doc: str = ""
    fixed_point: bool = False  # FixedPointDollars / FixedPointCount string
    fixed_point_items: str = ""  # item type of an array whose items are fixed-point strings
    fixed_point_deep: bool = False  # fixed-point strings inside nested arrays or maps
    fixed_point_places: int | None = None  # most decimal places a request may send, if the spec says
    nested_element: str = ""  # struct or enum inside nested arrays or maps, which validation skips
    required: bool = False
    base_kind: str = ""  # "string", "enum", "struct", "vector", ...
    element: str = ""  # struct or enum name for validation
    read_only: bool = False
    minimum: int | None = None
    maximum: int | None = None
    min_items: int | None = None
    max_items: int | None = None
    min_length: int | None = None
    max_length: int | None = None
    # Rules from the spec's go-validator tags (x-oapi-codegen-extra-tags) and number bounds.
    float_minimum: float | None = None
    float_maximum: float | None = None
    not_equal: list[int] = field(default_factory=list)
    one_of: list[int] = field(default_factory=list)  # allowed integer values
    charset: str = ""  # a key of GO_CHARSETS in generate.py
    date: bool = False  # a calendar date in YYYY-MM-DD form
    item_min_length: int | None = None  # for arrays of strings
    item_max_length: int | None = None
    item_minimum: int | None = None  # for arrays of integers
    item_maximum: int | None = None
    # Schema keywords validate() would drop. check_request_fields() stops on any in a request.
    unchecked: list[str] = field(default_factory=list)


@dataclass
class StructType:
    name: str
    members: list[Member] = field(default_factory=list)
    doc: str = ""


def check_schema(schema: dict, where: str, max_all_of: int) -> None:
    """Stops on schema features that would otherwise map to a wrong or empty type."""
    for keyword in UNSUPPORTED_KEYWORDS:
        if keyword in schema:
            raise SystemExit(f"{where}: `{keyword}` is not supported; extend tools/codegen first")
    if len(schema.get("allOf", [])) > max_all_of:
        raise SystemExit(f"{where}: `allOf` with {len(schema['allOf'])} members is not supported")
    ref = schema.get("$ref")
    if ref is not None and not re.fullmatch(r"#/components/schemas/[^/]+", ref):
        raise SystemExit(f"{where}: {ref} is not a component schema")


def check_identifier(owner: str, json_name: str) -> None:
    """Members keep their JSON names so Glaze can reflect them; each must be a C++ name."""
    if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", json_name) or json_name in CPP_RESERVED:
        raise SystemExit(f"{owner}.{json_name} needs a rename; add glz::meta support first")


def check_enums(enums: dict[str, EnumType]) -> None:
    for enum in enums.values():
        names = [enumerator(v) for v in enum.known]
        if len(set(names)) != len(names) or "Unknown" in names:
            raise SystemExit(f"enum {enum.name} has colliding enumerators: {names}")


def ordered_structs(structs: dict[str, StructType]) -> list[StructType]:
    """Structs in dependency order, so each is defined before it is used."""
    order: list[StructType] = []
    state: dict[str, int] = {}

    def visit(name: str) -> None:
        if state.get(name) == 2 or name not in structs:
            return
        if state.get(name) == 1:
            raise SystemExit(f"cycle through {name}")
        state[name] = 1
        for m in structs[name].members:
            for dep in (m.element, m.nested_element):
                if dep in structs:
                    visit(dep)
        state[name] = 2
        order.append(structs[name])

    for name in sorted(structs):
        visit(name)
    return order


def emit_enum(enum: EnumType) -> str:
    out = [line + "\n" for line in doc_lines(enum.doc, "")]
    unknown_doc = "`unknown`, or a value this SDK version does not know." if UNKNOWN_VALUE in enum.values \
        else "A value this SDK version does not know."
    numeric = bool(enum.values) and all(type(v) is int for v in enum.values)
    underlying = "std::int64_t" if numeric else "std::uint8_t"
    unknown = "Unknown = -1" if numeric else "Unknown"
    out.append(f"enum class {enum.name} : {underlying} {{\n\t{unknown}, ///< {unknown_doc}\n")
    for value in enum.known:
        doc = "empty string" if value == "" else f"`{value}`"
        out.append(f"\t{enumerator(value)}{f' = {value}' if numeric else ''}, ///< {doc}\n")
    out.append("};\n\n")
    out.append(f"[[nodiscard]] constexpr std::string_view to_string({enum.name} value) noexcept {{\n\tswitch (value) {{\n")
    for value in enum.known:
        out.append(f"\t\tcase {enum.name}::{enumerator(value)}:\n\t\t\treturn \"{value}\";\n")
    fallback = f'\t\t\treturn "{UNKNOWN_VALUE}";\n' if UNKNOWN_VALUE in enum.values else "\t\t\tbreak;\n"
    out.append(f"\t\tcase {enum.name}::Unknown:\n{fallback}\t}}\n\treturn \"\";\n}}\n\n")
    return "".join(out)


def emit_enum_parser(enum: EnumType, qualified: str, prefix: str = "") -> str:
    numeric = bool(enum.values) and all(type(v) is int for v in enum.values)
    input_type = "std::int64_t" if numeric else "std::string_view"
    out = [f"inline {qualified} parse_{prefix}{snake(enum.name)}({input_type} text) noexcept {{\n"]
    for value in enum.known:
        test = f"text == {value}" if numeric else ("text.empty()" if value == "" else f'text == "{value}"')
        out.append(f"\tif ({test}) {{\n\t\treturn {qualified}::{enumerator(value)};\n\t}}\n")
    out.append(f"\treturn {qualified}::Unknown;\n}}\n\n")
    return "".join(out)


def emit_enum_adapter(enum: EnumType, qualified: str, parser: str) -> str:
    """Glaze adapter that reads unknown strings as Unknown."""
    numeric = bool(enum.values) and all(type(v) is int for v in enum.values)
    write_value = f"static_cast<std::int64_t>(value)" if numeric else f"{qualified.rsplit('::', 1)[0]}::to_string(value)"
    write_type = "std::int64_t" if numeric else "std::string_view"
    if numeric:
        from_body = (
            "\t\tstd::int64_t text{};\n"
            "\t\tparse<JSON>::op<Opts>(text, ctx, it, end);\n"
            f"\t\tvalue = {parser}(text);\n"
        )
    else:
        from_body = f"\t\tkalshi::detail::parse_enum_string<Opts>(value, {parser}, ctx, it, end);\n"
    return (
        f"template <>\nstruct from<JSON, {qualified}> {{\n\ttemplate <auto Opts>\n"
        f"\tstatic void op({qualified}& value, auto&& ctx, auto&& it, auto&& end) {{\n"
        f"{from_body}\t}}\n}};\n\n"
        f"template <>\nstruct to<JSON, {qualified}> {{\n\ttemplate <auto Opts>\n"
        f"\tstatic void op(const {qualified}& value, auto&& ctx, auto&&... args) {{\n"
        f"\t\tconst {write_type} text = {write_value};\n"
        "\t\tserialize<JSON>::op<Opts>(text, ctx, args...);\n\t}\n};\n\n")


def emit_struct(struct: StructType) -> str:
    out = [line + "\n" for line in doc_lines(struct.doc, "")]
    out.append(f"struct {struct.name} {{\n")
    for m in struct.members:
        out.extend(line + "\n" for line in doc_lines(m.doc, "\t"))
        needs_init = m.required and m.base_kind in ("scalar", "enum", "container")
        init = "{}" if needs_init and not m.cpp_type.startswith("std::optional<") else ""
        out.append(f"\t{m.cpp_type} {m.json_name}{init};\n")
    out.append("};\n\n")
    return "".join(out)


def clang_format(path: Path, text: str) -> str:
    """Formats generated C++ with the repository style so lint and --check agree."""
    # `make` passes the clang-format it checks with, so both steps use one binary.
    binary = os.environ.get("CLANG_FORMAT") or shutil.which("clang-format-18") or shutil.which("clang-format")
    if binary is None:
        sys.exit("clang-format 18 is required to generate C++ sources")
    version = subprocess.run([binary, "--version"], capture_output=True, text=True, check=True).stdout
    if not re.search(r"version 18\.", version):
        sys.exit(f"clang-format 18 is required; found: {version.strip()}")
    result = subprocess.run([binary, f"--assume-filename={path}"], input=text, capture_output=True,
                            text=True, check=True, cwd=ROOT)
    return result.stdout
