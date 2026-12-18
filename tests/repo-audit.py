#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Public repository hygiene, secret, binary, link, and syntax guard."""
import pathlib
import py_compile
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]

FORBIDDEN_EXTS = {".so", ".ko", ".img", ".pem", ".key", ".p12", ".pfx", ".tar", ".gz", ".xz", ".zip", ".deb"}

FORBIDDEN_PATTERNS = {
    "private_key": re.compile(r"BEGIN (?:OPENSSH |RSA |EC |DSA |ENCRYPTED )?PRIVATE KEY"),
    "token": re.compile(r"\b(?:ghp_[A-Za-z0-9]{20,}|gho_[A-Za-z0-9]{20,}|glpat-[A-Za-z0-9_-]{15,}|sk-[A-Za-z0-9]{20,}|AKIA[0-9A-Z]{16})\b"),
    "private_domain": re.compile(r"cloud-pro\.online", re.I),
    "personal_email": re.compile(r"\bnik@mail\.com\b", re.I),
    "personal_path": re.compile(r"(?:/Users/[A-Za-z0-9._-]+|/home/zero)\b"),
    "personal_lan_ip": re.compile(r"\b10\.165\.\d+\.\d+\b"),
    "personal_serial": re.compile(r"\bTITAN20000003965\b"),
}


def tracked_files():
    if (ROOT / ".git").exists():
        out = subprocess.check_output(["git", "-C", str(ROOT), "ls-files"], text=True)
        return [ROOT / line for line in out.splitlines() if line]
    files = []
    for p in sorted(ROOT.rglob("*")):
        if not p.is_file():
            continue
        if any(part in {".git", "__pycache__", ".cache"} for part in p.parts):
            continue
        files.append(p)
    return files


def check_markdown_links(files):
    link_re = re.compile(r"\[[^\]]+\]\(([^)]+)\)")
    errors = []
    for p in files:
        if p.suffix != ".md":
            continue
        text = p.read_text(encoding="utf-8")
        for target in link_re.findall(text):
            if target.startswith(("http://", "https://", "mailto:", "#")):
                continue
            path_only = target.split("#", 1)[0]
            if not path_only:
                continue
            resolved = (p.parent / path_only).resolve()
            if not resolved.exists():
                errors.append(f"broken link in {p.relative_to(ROOT)}: {target}")
    return errors


def main():
    files = tracked_files()
    errors = []
    py_count = 0
    sh_count = 0

    for p in files:
        rel = p.relative_to(ROOT)
        if p.suffix.lower() in FORBIDDEN_EXTS:
            errors.append(f"forbidden artifact extension: {rel}")
            continue
        raw = p.read_bytes()
        if b"\x00" in raw[:8192]:
            errors.append(f"binary file committed: {rel}")
            continue
        text = raw.decode("utf-8", errors="strict")

        # Skip this audit script itself when matching literal policy regexes
        if rel != pathlib.Path("tests/repo-audit.py"):
            for name, rx in FORBIDDEN_PATTERNS.items():
                if rx.search(text):
                    errors.append(f"forbidden {name} match in {rel}")

        first_line = text.splitlines()[0] if text else ""
        if p.suffix == ".py" or (first_line.startswith("#!") and "python" in first_line):
            try:
                py_compile.compile(str(p), doraise=True)
                py_count += 1
            except py_compile.PyCompileError as exc:
                errors.append(f"python syntax error in {rel}: {exc}")
        elif p.suffix == ".sh" or (first_line.startswith("#!") and ("/sh" in first_line or "bash" in first_line)):
            shell = "bash" if "bash" in first_line else "sh"
            res = subprocess.run([shell, "-n", str(p)], capture_output=True, text=True)
            if res.returncode != 0:
                errors.append(f"{shell} syntax error in {rel}: {res.stderr.strip()}")
            sh_count += 1

    errors.extend(check_markdown_links(files))

    if errors:
        for err in errors:
            print(f"FAIL: {err}", file=sys.stderr)
        return 1

    print(f"PASS: audited {len(files)} files (0 binaries, 0 secrets/PII, 0 broken links, {py_count} py, {sh_count} sh)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
