#!/usr/bin/env python3
"""Validate governed Markdown metadata, relative links, and bilingual map entries."""

from __future__ import annotations

import re
import sys
from pathlib import Path
from urllib.parse import unquote


LINK_PATTERN = re.compile(r"(?<!!)\[[^\]]*\]\(([^)]+)\)")
SPLIT_LINK_PATTERN = re.compile(
    r"(?<!!)\[([^\]\n]+)\][ \t]*\n(?:[ \t]*>[ \t]*)?[ \t]*\(([^)\n]+)\)"
)
FENCE_PATTERN = re.compile(r"^\s{0,3}(?:>\s*)?(`{3,}|~{3,})")
INLINE_CODE_PATTERN = re.compile(r"(`+)(.*?)\1", re.DOTALL)
ENTRYPOINT_PATTERNS = (
    "README.md",
    "README_CN.md",
    "AGENTS.md",
    "CONTRIBUTING.md",
    "desktop/README.md",
    "android/README*.md",
    "ios/README.md",
    "ios/App/README.md",
    "go/guardian/ARCHITECTURE*.md",
    "tests/fuzz/README.md",
    "tests/integration/multipath/README.md",
    "tools/bench/README.md",
    "tools/corocc-patches/README.md",
    "benchmarks/*/README.md",
)
GOVERNED_NAME_PATTERN = re.compile(
    r"(?:^|[_-])(?:AUDIT|DESIGN|GOVERNANCE|PLAN)(?:[_-]|\.)",
    re.IGNORECASE,
)
METADATA_FIELDS = ("Status", "Type", "Last verified")


def _relative(path: Path, root: Path) -> str:
    return path.relative_to(root).as_posix()


def _governed(relative: str) -> bool:
    path = Path(relative)
    if relative.startswith((
        "docs/adr/",
        "docs/design/",
        "docs/governance/",
        "docs/superpowers/plans/",
        "docs/superpowers/specs/",
    )):
        return path.name.lower() != "readme.md"
    return bool(GOVERNED_NAME_PATTERN.search(path.name))


def _grandfathered(root: Path) -> set[str]:
    path = root / "docs/governance/METADATA_GRANDFATHERED.txt"
    if not path.exists():
        return set()
    return {
        line.strip()
        for line in path.read_text(encoding="utf-8").splitlines()
        if line.strip() and not line.lstrip().startswith("#")
    }


def _link_target(source: Path, raw_target: str) -> Path | None:
    target = raw_target.strip().split(maxsplit=1)[0].strip("<>")
    if not target or target.startswith(("#", "/", "mailto:")):
        return None
    if re.match(r"^[a-z][a-z0-9+.-]*:", target, re.IGNORECASE):
        return None
    target = unquote(target.split("#", 1)[0])
    return (source.parent / target).resolve()


def _strip_code_for_links(text: str) -> list[str]:
    """Return 1:1 lines with fenced code blocks and inline code removed."""
    unfrozen: list[str] = []
    fence: str | None = None
    for line in text.splitlines():
        match = FENCE_PATTERN.match(line)
        if match:
            marker = match.group(1)
            if fence is None:
                fence = marker
                unfrozen.append("")
                continue
            if marker[0] == fence[0] and len(marker) >= len(fence):
                fence = None
                unfrozen.append("")
                continue
        unfrozen.append("" if fence is not None else line)

    stripped: list[str] = []
    paragraph: list[str] = []

    def flush_paragraph() -> None:
        if not paragraph:
            return
        joined = "\n".join(paragraph)
        cleaned = INLINE_CODE_PATTERN.sub(
            lambda m: "\n" * m.group(0).count("\n"),
            joined,
        )
        stripped.extend(cleaned.split("\n"))
        paragraph.clear()

    for line in unfrozen:
        if line.strip():
            paragraph.append(line)
        else:
            flush_paragraph()
            stripped.append("")
    flush_paragraph()
    return stripped


def _check_markdown_links(root: Path, path: Path, violations: list[str]) -> None:
    relative = _relative(path, root)
    text = path.read_text(encoding="utf-8", errors="replace")
    prose_lines = _strip_code_for_links(text)
    for line_number, prose in enumerate(prose_lines, 1):
        if not prose:
            continue
        for match in LINK_PATTERN.finditer(prose):
            target = _link_target(path, match.group(1))
            if target is not None and not target.exists():
                violations.append(
                    f"{relative}:{line_number}: broken relative link: {match.group(1)}"
                )

    prose_text = "\n".join(prose_lines)
    for match in SPLIT_LINK_PATTERN.finditer(prose_text):
        line_number = prose_text[: match.start()].count("\n") + 1
        violations.append(
            f"{relative}:{line_number}: newline-split Markdown link: [{match.group(1)}]({match.group(2)})"
        )


def check_repository(root: Path) -> list[str]:
    root = root.resolve()
    docs = root / "docs"
    violations: list[str] = []
    grandfathered = _grandfathered(root)
    docs_files = sorted(docs.rglob("*.md")) if docs.exists() else []
    entrypoint_files = sorted(
        {
            path
            for pattern in ENTRYPOINT_PATTERNS
            for path in root.glob(pattern)
            if path.is_file()
        }
    )

    for path in docs_files:
        relative = _relative(path, root)
        text = path.read_text(encoding="utf-8", errors="replace")
        if _governed(relative) and relative not in grandfathered:
            header_lines: list[str] = []
            in_fence = False
            for line in text.splitlines():
                if line.lstrip().startswith("```"):
                    in_fence = not in_fence
                elif not in_fence:
                    header_lines.append(line)
                if len(header_lines) >= 20:
                    break
            header = "\n".join(header_lines)
            missing = [
                field
                for field in METADATA_FIELDS
                if not re.search(rf"^>\s*{re.escape(field)}\s*:\s*\S", header, re.MULTILINE)
            ]
            if missing:
                violations.append(
                    f"{relative}:1: missing document metadata: {', '.join(missing)}"
                )
        _check_markdown_links(root, path, violations)

    seen = set(docs_files)
    for path in entrypoint_files:
        if path not in seen:
            _check_markdown_links(root, path, violations)

    index = docs / "README.md"
    if index.exists():
        for line_number, line in enumerate(
            index.read_text(encoding="utf-8", errors="replace").splitlines(), 1
        ):
            targets = [match.group(1).split("#", 1)[0] for match in LINK_PATTERN.finditer(line)]
            if len(targets) != 2:
                continue
            english, chinese = targets
            if not english.endswith(".md") or chinese != english[:-3] + "_CN.md":
                continue
            for target in (english, chinese):
                if not (docs / target).exists():
                    violations.append(
                        f"docs/README.md:{line_number}: missing bilingual document: {target}"
                    )
    return violations


def main(argv: list[str]) -> int:
    root = Path(argv[1]).resolve() if len(argv) > 1 else Path(__file__).resolve().parents[1]
    violations = check_repository(root)
    if violations:
        print("Documentation violations:")
        for violation in violations:
            print(violation)
        return 1
    print("PASS: documentation metadata and links")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
