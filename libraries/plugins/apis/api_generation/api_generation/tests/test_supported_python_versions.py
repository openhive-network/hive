"""
hiveio-api supports Python 3.12 (`python = ">=3.12,<4"`), tested in CI on a newer one.

`typing.get_type_hints()` of Python 3.12.0 - 3.12.3 (e.g. Ubuntu 24.04) cannot resolve type parameters of classes and
functions in the syntax of PEP 695 (`class C[T]`, `def f[T]`) under `from __future__ import annotations` (CPython
gh-114053): it raises `NameError`, e.g. for every operation of HF26 when `Hf26Envelope` was `class Hf26Envelope[ValueT]`.
Type aliases (`type A = ...`) are not affected. The package declares type parameters as `TypeVar`s - checked in the
source, as newer Pythons do not show the error.
"""

from __future__ import annotations

import ast
from typing import TYPE_CHECKING

import pytest

from tests.generated_package import PACKAGE_DIR, TEMPLATE_DIR, use_generated_package

if TYPE_CHECKING:
    from pathlib import Path


def _pep695_type_parameters(module: Path) -> list[str]:
    """Classes and functions of the module with type parameters in the syntax of PEP 695, as `<path>:<line> <name>`."""
    return [
        f"{module}:{node.lineno} {node.name}"
        for node in ast.walk(ast.parse(module.read_text(), filename=str(module)))
        if isinstance(node, ast.ClassDef | ast.FunctionDef | ast.AsyncFunctionDef) and node.type_params
    ]


@pytest.mark.parametrize("directory", [TEMPLATE_DIR, PACKAGE_DIR], ids=["template", "generated"])
def test_package_declares_no_type_parameters_of_classes_and_functions_in_the_syntax_of_pep_695(directory: Path) -> None:
    # ARRANGE
    if directory == PACKAGE_DIR and not use_generated_package():
        pytest.skip("hiveio_api package is not generated")
    modules = sorted(directory.rglob("*.py"))
    assert modules, directory

    # ACT
    places = [place for module in modules for place in _pep695_type_parameters(module)]

    # ASSERT
    assert not places, "\n".join(places)
