"""
Validation models of free-form objects - components of openapi.json declaring `additionalProperties: true` (e.g.
`fc::variant_object` built by hived, whose keys grow with releases) accept fields they do not list.

The generator gives all validation models one base class rejecting unknown fields (`PreconfiguredBaseModel`), so the
models of such components are relaxed after generation (`forbid_unknown_fields=False` in their class definitions).
"""

from __future__ import annotations

import ast
import json
from typing import TYPE_CHECKING, Final, cast

from api_generation.common import pascal_case
from api_generation.generate_description import DEFAULT_FORM_SUFFIX

if TYPE_CHECKING:
    from collections.abc import Collection
    from pathlib import Path

_FORBID_UNKNOWN_FIELDS: Final[str] = "forbid_unknown_fields"


def free_form_models(openapi_json_path: Path) -> set[str]:
    """
    Names of the models of the components of openapi.json declaring `additionalProperties: true`.

    Args:
        openapi_json_path: openapi.json - models are named after its components (`<name>_default` as `<name>`, see
            `strip_default_suffixes`).
    """
    schemas = json.loads(openapi_json_path.read_text(encoding="utf-8"))["components"]["schemas"]
    return {
        pascal_case(name.removesuffix(DEFAULT_FORM_SUFFIX))
        for name, schema in schemas.items()
        if isinstance(schema, dict) and schema.get("additionalProperties") is True
    }


def allow_unknown_fields(files: list[Path], models: Collection[str]) -> set[str]:
    """
    Make the given generated validation models (in any of the files) accept unknown fields.

    Models of `models` which are not generated (not used by the generated APIs) are left out.

    Args:
        files: Generated modules of validation models.
        models: Names of the models to relax.

    Returns:
        Names of the relaxed models.
    """
    relaxed: set[str] = set()
    for file in files:
        lines = file.read_text().splitlines(keepends=True)
        module = ast.parse("".join(lines))
        classes = [node for node in module.body if isinstance(node, ast.ClassDef) and node.name in models]
        for node in classes:
            if declared := next((kw for kw in node.keywords if kw.arg == _FORBID_UNKNOWN_FIELDS), None):
                _replace(lines, declared.value, "False")
            else:
                arguments: list[ast.expr | ast.keyword] = [*node.bases, *node.keywords]
                last = max(arguments, key=lambda arg: (arg.end_lineno or 0, arg.end_col_offset or 0))
                _insert_after(lines, last, f", {_FORBID_UNKNOWN_FIELDS}=False")
            relaxed.add(node.name)
        if classes:
            file.write_text("".join(lines))
    return relaxed


def _insert_after(lines: list[str], node: ast.expr | ast.keyword, text: str) -> None:
    row, column = cast("int", node.end_lineno) - 1, cast("int", node.end_col_offset)
    line = lines[row].encode()  # ast offsets count bytes of UTF-8
    lines[row] = (line[:column] + text.encode() + line[column:]).decode()


def _replace(lines: list[str], node: ast.expr, text: str) -> None:
    """Replace the source of a single-line expression (a keyword value of a class definition)."""
    row = node.lineno - 1
    line = lines[row].encode()
    lines[row] = (line[: node.col_offset] + text.encode() + line[cast("int", node.end_col_offset) :]).decode()
