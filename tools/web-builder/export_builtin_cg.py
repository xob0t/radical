"""Extracts Radical's built-in Cg programs and internal GXM shader jobs into a plain JSON manifest.

Reads directly from Radical's C++ sources (`runtime/render/builtin_cg.cpp`, `runtime/gfx/gxm/shader_cache.h`,
`runtime/gfx/gxm/shader_cache.cpp`) so browser builders (`tools/web-builder/cg_jobs.py`) never duplicate C++ shader
code. Requires only the Python standard library.

    python -I tools/web-builder/export_builtin_cg.py [-o builtin-cg.json] [--radical <repo>]
"""

import argparse
import json
import re
import sys
from pathlib import Path

sys.dont_write_bytecode = True

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]

BUILTIN_CG_FORMAT = 1

_SHADER_CACHE_H = Path("runtime") / "gfx" / "gxm" / "shader_cache.h"
_SHADER_CACHE_CPP = Path("runtime") / "gfx" / "gxm" / "shader_cache.cpp"
_BUILTIN_CG_CPP = Path("runtime") / "render" / "builtin_cg.cpp"

_BOOL_FLAGS = (
    "allows_lit_sprite_batch",
    "has_spot_cookie_variant",
    "cross_stage_light_defines",
    "sprite_spot_scissor",
    "match_pass_alpha_mode",
    "zero_alpha_sprite_cull",
)


class ExportBuiltinCgError(Exception):
    pass


def _read_lf(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8").replace("\r\n", "\n")
    except OSError as exc:
        raise ExportBuiltinCgError(f"cannot read {path}: {exc}") from None


def _read_raw_string(text: str, pos: int) -> tuple[str, int]:
    """Parses a C++ raw string literal starting at `R"` at `pos`, returning `(value, end_pos)`."""
    if not text.startswith('R"', pos):
        raise ExportBuiltinCgError(f"expected raw string literal at offset {pos}")
    paren = text.find("(", pos + 2)
    if paren < 0:
        raise ExportBuiltinCgError(f"unterminated raw string delimiter at offset {pos}")
    delim = text[pos + 2:paren]
    close = f"){delim}\""
    end = text.find(close, paren + 1)
    if end < 0:
        raise ExportBuiltinCgError(f"unterminated raw string literal R\"{delim}(... at offset {pos}")
    return text[paren + 1:end], end + len(close)


def _read_c_string(text: str, pos: int) -> tuple[str, int]:
    """Parses a standard C++ string literal starting at `"` at `pos`, returning `(value, end_pos)`."""
    if pos >= len(text) or text[pos] != '"':
        raise ExportBuiltinCgError(f"expected string literal at offset {pos}")
    out = []
    i = pos + 1
    n = len(text)
    escapes = {"n": "\n", "r": "\r", "t": "\t", "\\": "\\", '"': '"', "0": "\0"}
    while i < n:
        ch = text[i]
        if ch == '"':
            return "".join(out), i + 1
        if ch == "\\":
            i += 1
            if i >= n:
                raise ExportBuiltinCgError(f"unterminated escape in string literal at offset {pos}")
            esc = text[i]
            if esc not in escapes:
                raise ExportBuiltinCgError(f"unsupported escape \\{esc} at offset {i}")
            out.append(escapes[esc])
            i += 1
        else:
            out.append(ch)
            i += 1
    raise ExportBuiltinCgError(f"unterminated string literal at offset {pos}")


def _skip_ws_and_comments(text: str, pos: int) -> int:
    n = len(text)
    while pos < n:
        ch = text[pos]
        if ch in " \t\r\n":
            pos += 1
        elif text.startswith("//", pos):
            nl = text.find("\n", pos + 2)
            pos = n if nl < 0 else nl + 1
        elif text.startswith("/*", pos):
            end = text.find("*/", pos + 2)
            if end < 0:
                raise ExportBuiltinCgError(f"unterminated block comment at offset {pos}")
            pos = end + 2
        else:
            break
    return pos


def _strip_comments_outside_strings(text: str) -> str:
    """Strips // and /* */ comments while preserving raw and regular C++ string literals verbatim."""
    out = []
    i = 0
    n = len(text)
    while i < n:
        if text.startswith('R"', i):
            _, end = _read_raw_string(text, i)
            out.append(text[i:end])
            i = end
        elif text[i] == '"':
            _, end = _read_c_string(text, i)
            out.append(text[i:end])
            i = end
        elif text.startswith("//", i):
            nl = text.find("\n", i + 2)
            if nl < 0:
                break
            out.append("\n")
            i = nl + 1
        elif text.startswith("/*", i):
            end = text.find("*/", i + 2)
            if end < 0:
                raise ExportBuiltinCgError(f"unterminated block comment at offset {i}")
            out.append(" ")
            i = end + 2
        else:
            out.append(text[i])
            i += 1
    return "".join(out)


def _extract_compile_options(shader_cache_h: str) -> tuple[int, str]:
    """Extracts `kCacheSchema` and `compile_options_text()` from `shader_cache.h`."""
    def _int_const(name: str) -> int:
        m = re.search(rf"\bconstexpr\s+(?:uint32_t|int)\s+{name}\s*=\s*(\d+)\s*;", shader_cache_h)
        if not m:
            raise ExportBuiltinCgError(f"shader_cache.h: missing constexpr {name}")
        return int(m.group(1))

    m_entry = re.search(r'\bconstexpr\s+const\s+char\*\s+kCompileEntry\s*=\s*"([^"]+)"\s*;', shader_cache_h)
    if not m_entry:
        raise ExportBuiltinCgError("shader_cache.h: missing constexpr kCompileEntry")

    schema = _int_const("kCacheSchema")
    options = (
        f"entry={m_entry.group(1)}"
        f" fx={_int_const('kCompileUseFx')}"
        f" O{_int_const('kCompileOptimizationLevel')}"
        f" fastmath={_int_const('kCompileFastmath')}"
        f" fastprecision={_int_const('kCompileFastprecision')}"
        f" fastint={_int_const('kCompileFastint')}"
        f" W{_int_const('kCompileWarningLevel')}"
        f" locale=en"
    )
    return schema, options


def _extract_named_string_consts(text: str) -> dict[str, str]:
    """Extracts top-level `const char* [const] name = ...;` and `const std::string name = ...;` constants,
    plus `#define MACRO R"(...)"` string macros used for adjacent-literal concatenation."""
    macros: dict[str, str] = {}
    for m in re.finditer(r'^[ \t]*#define[ \t]+([A-Za-z_][A-Za-z0-9_]*)[ \t]+(?=R")', text, re.MULTILINE):
        val, _ = _read_raw_string(text, m.end())
        macros[m.group(1)] = val

    consts: dict[str, str] = {}
    decl_re = re.compile(
        r'\bconst\s+(?:char\s*\*(?:\s*const)?|std::string)\s+([A-Za-z_][A-Za-z0-9_]*)\s*='
    )
    pos = 0
    while True:
        m = decl_re.search(text, pos)
        if not m:
            break
        name = m.group(1)
        i = _skip_ws_and_comments(text, m.end())
        parts = []
        valid = True
        while i < len(text):
            i = _skip_ws_and_comments(text, i)
            if i < len(text) and text[i] == ";":
                i += 1
                break
            if text.startswith('R"', i):
                val, i = _read_raw_string(text, i)
                parts.append(val)
            elif i < len(text) and text[i] == '"':
                val, i = _read_c_string(text, i)
                parts.append(val)
            else:
                ident = re.match(r"[A-Za-z_][A-Za-z0-9_]*", text[i:])
                if ident and ident.group(0) in macros:
                    parts.append(macros[ident.group(0)])
                    i += len(ident.group(0))
                else:
                    valid = False
                    break
        if valid and parts:
            consts[name] = "".join(parts)
        pos = i if valid else m.end()
    return consts


def _extract_job_func(text: str, func_name: str, consts: dict[str, str]) -> dict:
    """Extracts a `const CgCompileJob& <func_name>()` factory from `shader_cache.cpp`."""
    m = re.search(rf"\bconst\s+CgCompileJob&\s+{re.escape(func_name)}\s*\(\s*\)\s*\{{", text)
    if not m:
        raise ExportBuiltinCgError(f"shader_cache.cpp: missing function {func_name}()")
    body = _extract_brace_block(text, m.end() - 1)

    st_m = re.search(r"\bj\.stage\s*=\s*Stage::(Vertex|Fragment)\s*;", body)
    if not st_m:
        raise ExportBuiltinCgError(f"shader_cache.cpp: {func_name}() missing j.stage")
    stage = 0 if st_m.group(1) == "Vertex" else 1

    lbl_m = re.search(r'\bj\.label\s*=\s*"([^"]+)"\s*;', body)
    if not lbl_m:
        raise ExportBuiltinCgError(f"shader_cache.cpp: {func_name}() missing j.label")
    label = lbl_m.group(1)

    src_m = re.search(r"\bj\.source\s*=\s*", body)
    if not src_m:
        raise ExportBuiltinCgError(f"shader_cache.cpp: {func_name}() missing j.source")
    i = _skip_ws_and_comments(body, src_m.end())
    if body.startswith('R"', i):
        source, _ = _read_raw_string(body, i)
    else:
        ident = re.match(r"([A-Za-z_][A-Za-z0-9_]*)\s*;", body[i:])
        if not ident or ident.group(1) not in consts:
            raise ExportBuiltinCgError(f"shader_cache.cpp: {func_name}() has unrecognized j.source")
        source = consts[ident.group(1)]

    return {"stage": stage, "label": label, "source": source, "defines": []}


def _extract_brace_block(text: str, open_pos: int) -> str:
    """Returns the substring inside `{ ... }` starting at `open_pos`, skipping string literals and comments."""
    if text[open_pos] != "{":
        raise ExportBuiltinCgError(f"expected '{{' at offset {open_pos}")
    depth = 0
    i = open_pos
    n = len(text)
    while i < n:
        if text.startswith('R"', i):
            _, i = _read_raw_string(text, i)
            continue
        if text[i] == '"':
            _, i = _read_c_string(text, i)
            continue
        if text.startswith("//", i):
            nl = text.find("\n", i + 2)
            i = n if nl < 0 else nl + 1
            continue
        if text.startswith("/*", i):
            end = text.find("*/", i + 2)
            if end < 0:
                raise ExportBuiltinCgError(f"unterminated comment in block at {open_pos}")
            i = end + 2
            continue
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[open_pos + 1:i]
        i += 1
    raise ExportBuiltinCgError(f"unterminated '{{' block at offset {open_pos}")


def _split_top_level(text: str, sep: str) -> list[str]:
    """Splits `text` by single-char `sep` outside `(...)`, `{...}`, and string literals."""
    parts = []
    start = 0
    depth_p = 0
    depth_b = 0
    i = 0
    n = len(text)
    while i < n:
        if text.startswith('R"', i):
            _, i = _read_raw_string(text, i)
            continue
        if text[i] == '"':
            _, i = _read_c_string(text, i)
            continue
        ch = text[i]
        if ch == "(":
            depth_p += 1
        elif ch == ")":
            depth_p -= 1
        elif ch == "{":
            depth_b += 1
        elif ch == "}":
            depth_b -= 1
        elif ch == sep and depth_p == 0 and depth_b == 0:
            parts.append(text[start:i])
            start = i + 1
        i += 1
    parts.append(text[start:])
    return parts


def _eval_string_expr(expr: str, env: dict[str, str]) -> str:
    """Evaluates C++ string expressions used in `builtin_cg_programs()`."""
    expr = expr.strip()
    if not expr:
        raise ExportBuiltinCgError("empty string expression in builtin_cg.cpp")
    # Strip trailing `.c_str()` if wrapped in parens or direct
    if expr.endswith(".c_str()"):
        expr = expr[:-len(".c_str()")].strip()
    # Unwrap balanced outer parentheses if they enclose the whole expression
    while expr.startswith("(") and expr.endswith(")"):
        depth = 0
        i = 0
        n = len(expr)
        balanced_whole = True
        while i < n:
            if expr.startswith('R"', i):
                _, i = _read_raw_string(expr, i)
                continue
            if expr[i] == '"':
                _, i = _read_c_string(expr, i)
                continue
            if expr[i] == "(":
                depth += 1
            elif expr[i] == ")":
                depth -= 1
                if depth == 0 and i < n - 1:
                    balanced_whole = False
                    break
            i += 1
        if balanced_whole:
            expr = expr[1:-1].strip()
        else:
            break

    # Split top-level `+` concatenation
    plus_parts = _split_top_level(expr, "+")
    if len(plus_parts) > 1:
        return "".join(_eval_string_expr(part, env) for part in plus_parts)

    if expr.startswith("cat(") and expr.endswith(")"):
        inner = expr[4:-1].strip()
        if not (inner.startswith("{") and inner.endswith("}")):
            raise ExportBuiltinCgError(f"unsupported cat(...) call: {expr!r}")
        items = _split_top_level(inner[1:-1], ",")
        return "".join(_eval_string_expr(item, env) for item in items if item.strip())

    if expr.startswith("std::string(") and expr.endswith(")"):
        return _eval_string_expr(expr[len("std::string("):-1], env)

    if expr.startswith('R"'):
        val, end = _read_raw_string(expr, 0)
        if expr[end:].strip():
            raise ExportBuiltinCgError(f"unexpected trailing tokens after raw string: {expr!r}")
        return val

    if expr.startswith('"'):
        val, end = _read_c_string(expr, 0)
        if expr[end:].strip():
            raise ExportBuiltinCgError(f"unexpected trailing tokens after string: {expr!r}")
        return val

    if re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", expr):
        if expr not in env:
            raise ExportBuiltinCgError(f"unknown string identifier {expr!r} in builtin_cg.cpp")
        return env[expr]

    raise ExportBuiltinCgError(f"unsupported string expression in builtin_cg.cpp: {expr!r}")


def _parse_builtin_call(call_expr: str, env: dict[str, str]) -> dict:
    call_expr = call_expr.strip()
    if not (call_expr.startswith("builtin(") and call_expr.endswith(")")):
        raise ExportBuiltinCgError(f"expected builtin(...) call, got: {call_expr!r}")
    args = [a.strip() for a in _split_top_level(call_expr[len("builtin("):-1], ",")]
    if len(args) not in (3, 4):
        raise ExportBuiltinCgError(f"builtin(...) expected 3 or 4 arguments, got {len(args)}: {call_expr!r}")
    shader = _eval_string_expr(args[0], env)
    vertex = _eval_string_expr(args[1], env)
    fragment = _eval_string_expr(args[2], env)
    pass_idx = int(args[3]) if len(args) == 4 else 0
    return {
        "shader": shader,
        "pass": pass_idx,
        "keywords": [],
        "allowed_keywords": [],
        "vertex": vertex,
        "fragment": fragment,
        **{flag: False for flag in _BOOL_FLAGS},
    }


def _parse_string_list(expr: str, env: dict[str, str]) -> list[str]:
    expr = expr.strip()
    if not (expr.startswith("{") and expr.endswith("}")):
        raise ExportBuiltinCgError(f"expected braced string list, got: {expr!r}")
    items = _split_top_level(expr[1:-1], ",")
    return [_eval_string_expr(it, env) for it in items if it.strip()]


def _execute_statements(body: str, env: dict[str, str], programs: list[dict]) -> None:
    """Executes the declarative statements inside `builtin_cg_programs()`."""
    body = _strip_comments_outside_strings(body)
    pos = 0
    n = len(body)
    local_progs: dict[str, dict] = {}
    while pos < n:
        pos = _skip_ws_and_comments(body, pos)
        if pos >= n:
            break
        # Block `{ ... }`
        if body[pos] == "{":
            inner = _extract_brace_block(body, pos)
            _execute_statements(inner, dict(env), programs)
            pos += len(inner) + 2
            continue
        # Range-based for over string literals: `for (const char* var : {"a", "b"}) { ... }`
        for_m = re.match(
            r"for\s*\(\s*const\s+char\s*\*\s*([A-Za-z_][A-Za-z0-9_]*)\s*:\s*(\{[^}]*\})\s*\)\s*(?=\{)",
            body[pos:],
        )
        if for_m:
            var_name = for_m.group(1)
            values = _parse_string_list(for_m.group(2), env)
            block_start = pos + for_m.end()
            inner = _extract_brace_block(body, block_start)
            for val in values:
                sub_env = dict(env)
                sub_env[var_name] = val
                _execute_statements(inner, sub_env, programs)
            pos = block_start + len(inner) + 2
            continue

        # Read up to next top-level `;`
        semi = -1
        i = pos
        depth_p = 0
        depth_b = 0
        while i < n:
            if body.startswith('R"', i):
                _, i = _read_raw_string(body, i)
                continue
            if body[i] == '"':
                _, i = _read_c_string(body, i)
                continue
            ch = body[i]
            if ch == "(":
                depth_p += 1
            elif ch == ")":
                depth_p -= 1
            elif ch == "{":
                depth_b += 1
            elif ch == "}":
                depth_b -= 1
            elif ch == ";" and depth_p == 0 and depth_b == 0:
                semi = i
                break
            i += 1
        if semi < 0:
            raise ExportBuiltinCgError(f"unterminated statement in builtin_cg_programs(): {body[pos:pos + 80]!r}")
        stmt = body[pos:semi].strip()
        pos = semi + 1
        if not stmt:
            continue

        if stmt in ("std::vector<CgProgram> v", "return v"):
            continue

        # `const std::string name = expr`
        str_m = re.match(r"^const\s+std::string\s+([A-Za-z_][A-Za-z0-9_]*)\s*=\s*(.+)$", stmt, re.DOTALL)
        if str_m:
            env[str_m.group(1)] = _eval_string_expr(str_m.group(2), env)
            continue

        # `CgProgram name = builtin(...)`
        cg_m = re.match(r"^CgProgram\s+([A-Za-z_][A-Za-z0-9_]*)\s*=\s*(.+)$", stmt, re.DOTALL)
        if cg_m:
            local_progs[cg_m.group(1)] = _parse_builtin_call(cg_m.group(2), env)
            continue

        # `name.flag = true|false` or `name.allowed_keywords = {...}` or `name.keywords = {...}`
        attr_m = re.match(r"^([A-Za-z_][A-Za-z0-9_]*)\.([A-Za-z_][A-Za-z0-9_]*)\s*=\s*(.+)$", stmt, re.DOTALL)
        if attr_m and attr_m.group(1) in local_progs:
            var_name, field, rhs = attr_m.group(1), attr_m.group(2), attr_m.group(3).strip()
            if field in _BOOL_FLAGS:
                if rhs not in ("true", "false"):
                    raise ExportBuiltinCgError(f"unexpected bool value for {var_name}.{field}: {rhs!r}")
                local_progs[var_name][field] = rhs == "true"
            elif field in ("allowed_keywords", "keywords"):
                local_progs[var_name][field] = _parse_string_list(rhs, env)
            else:
                raise ExportBuiltinCgError(f"unsupported CgProgram field assignment {var_name}.{field} in builtin_cg.cpp")
            continue

        # `v.push_back(builtin(...))` or `v.push_back(std::move(name))` or `v.push_back(name)`
        push_m = re.match(r"^v\.push_back\s*\((.+)\)$", stmt, re.DOTALL)
        if push_m:
            arg = push_m.group(1).strip()
            move_m = re.match(r"^std::move\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)$", arg)
            if move_m:
                var_name = move_m.group(1)
                if var_name not in local_progs:
                    raise ExportBuiltinCgError(f"unknown CgProgram variable {var_name!r}")
                programs.append(local_progs.pop(var_name))
            elif arg in local_progs:
                programs.append(local_progs.pop(arg))
            elif arg.startswith("builtin("):
                programs.append(_parse_builtin_call(arg, env))
            else:
                raise ExportBuiltinCgError(f"unsupported v.push_back(...) argument in builtin_cg.cpp: {arg!r}")
            continue

        raise ExportBuiltinCgError(f"unrecognized statement in builtin_cg_programs(): {stmt!r}")


def extract_builtin_cg(radical_root: Path = REPO) -> dict:
    """Extracts Radical's built-in Cg programs and internal GXM compile jobs from the C++ sources."""
    root = Path(radical_root).resolve()
    sc_h = _read_lf(root / _SHADER_CACHE_H)
    sc_cpp = _read_lf(root / _SHADER_CACHE_CPP)
    bcg_cpp = _read_lf(root / _BUILTIN_CG_CPP)

    cache_schema, compile_options = _extract_compile_options(sc_h)
    sc_consts = _extract_named_string_consts(sc_cpp)
    for req in ("kClearVertexCg", "kClearFragmentCg"):
        if req not in sc_consts:
            raise ExportBuiltinCgError(f"shader_cache.cpp: missing {req}")

    internal_jobs = {
        "clear": [
            {"stage": 0, "label": "<gxm-clear> vertex", "source": sc_consts["kClearVertexCg"], "defines": []},
            {"stage": 1, "label": "<gxm-clear> fragment", "source": sc_consts["kClearFragmentCg"], "defines": []},
        ],
        "sprite_grid": [
            _extract_job_func(sc_cpp, "sprite_grid_job", sc_consts),
            _extract_job_func(sc_cpp, "sprite_grid_base_job", sc_consts),
            _extract_job_func(sc_cpp, "sprite_alpha_job", sc_consts),
        ],
        "legacy_prepass": [
            _extract_job_func(sc_cpp, "legacy_prepass_vertex_job", sc_consts),
            _extract_job_func(sc_cpp, "legacy_prepass_fragment_job", sc_consts),
            _extract_job_func(sc_cpp, "legacy_prepass_copy_fragment_job", sc_consts),
            _extract_job_func(sc_cpp, "legacy_prepass_unshadowed_fragment_job", sc_consts),
            _extract_job_func(sc_cpp, "legacy_shadow_caster_vertex_job", sc_consts),
            _extract_job_func(sc_cpp, "legacy_shadow_depth_fragment_job", sc_consts),
            _extract_job_func(sc_cpp, "legacy_shadow_cutout_vertex_job", sc_consts),
            _extract_job_func(sc_cpp, "legacy_shadow_cutout_fragment_job", sc_consts),
        ],
    }

    bcg_consts = _extract_named_string_consts(bcg_cpp)
    fn_m = re.search(r"const\s+std::vector<CgProgram>&\s+builtin_cg_programs\s*\(\s*\)\s*\{", bcg_cpp)
    if not fn_m:
        raise ExportBuiltinCgError("builtin_cg.cpp: missing builtin_cg_programs()")
    fn_body = _extract_brace_block(bcg_cpp, fn_m.end() - 1)
    lam_m = re.search(r"static\s+const\s+std::vector<CgProgram>\s+programs\s*=\s*\[\s*\]\s*\{", fn_body)
    if not lam_m:
        raise ExportBuiltinCgError("builtin_cg.cpp: missing programs initializer lambda")
    lam_body = _extract_brace_block(fn_body, lam_m.end() - 1)

    programs: list[dict] = []
    _execute_statements(lam_body, dict(bcg_consts), programs)
    if not programs:
        raise ExportBuiltinCgError("builtin_cg.cpp: extracted zero built-in Cg programs")

    return {
        "format": BUILTIN_CG_FORMAT,
        "cache_schema": cache_schema,
        "compile_options": compile_options,
        "internal_jobs": internal_jobs,
        "programs": programs,
    }


def export_builtin_cg_bytes(radical_root: Path = REPO) -> bytes:
    """Returns canonical UTF-8 JSON bytes for `builtin-cg.json`."""
    doc = extract_builtin_cg(radical_root)
    return (json.dumps(doc, indent=2, ensure_ascii=True) + "\n").encode("utf-8")


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--radical", type=Path, default=REPO, help="Radical repository root (default: this repo)")
    ap.add_argument("-o", "--out", type=Path, help="Output JSON file path (default: print to stdout)")
    args = ap.parse_args(argv)
    try:
        data = export_builtin_cg_bytes(args.radical)
    except ExportBuiltinCgError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_bytes(data)
    else:
        sys.stdout.buffer.write(data)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
