#!/usr/bin/env python3
"""Transform f2c (-a -A) translated SPICELIB C files into reentrant SpiceContext* C.

Design invariants:
  1. Zero writable global or static variables remain in any translated .c file.
  2. Every function-local static (SAVE / DATA) is hoisted into a lazily
     allocated per-function struct owned by SpiceContext.
  3. All non-zero DATA initializers are copied from static const templates.
  4. SpiceContext *spice_ctx__ is threaded through all SPICELIB routines,
     EXTERNAL callbacks, and stateful libf2c I/O calls.
"""

from __future__ import annotations

import argparse
import re
from dataclasses import dataclass
from pathlib import Path

STATEFUL_F2C_IO = frozenset({
    "f_open", "f_clos", "f_inqu", "f_rew",
    "s_rdue", "e_rdue", "s_wdue", "e_wdue",
    "s_rsfe", "e_rsfe", "s_wsfe", "e_wsfe",
    "s_rsle", "e_rsle", "s_wsle", "e_wsle",
    "do_fio", "do_lio", "do_uio",
})

OS_EXTERNS = frozenset({"date_and_time__", "exit_"})

# Translated SPICELIB routines whose definitions are renamed so runtime/
# can wrap them with a fast cached implementation and fall back cleanly.
INTERCEPTED_DEFS = {
    "zzdynrot_": "zzdynrot_uncached_",
    "zzdynrt0_": "zzdynrt0_uncached_",
    "zzdynfrm_": "zzdynfrm_uncached_",
    "zzdynfr0_": "zzdynfr0_uncached_",
    "zznamfrm_": "zznamfrm_uncached_",
    "namfrm_":   "namfrm_uncached_",
    "frinfo_":   "frinfo_uncached_",
    "tkfram_":   "tkfram_uncached_",
    "zzbods2c_": "zzbods2c_uncached_",
    "bods2c_":   "bods2c_uncached_",
    "zzprscor_": "zzprscor_uncached_",
    "zzpctrck_": "zzpctrck_uncached_",
    "dafgda_":   "dafgda_uncached_",
    "spksfs_":   "spksfs_uncached_",
    "spkpvn_":   "spkpvn_uncached_",
    "spkr02_":   "spkr02_uncached_",
    "spkr03_":   "spkr03_uncached_",
    "spkr09_":   "spkr09_uncached_",
    "spkr19_":   "spkr19_uncached_",
    "pckr02_":   "pckr02_uncached_",
    "ckr03_":    "ckr03_uncached_",
    "ckmeta_":   "ckmeta_uncached_",
    "zzsclk_":   "zzsclk_uncached_",
    "deltet_":   "deltet_uncached_",
    "unitim_":   "unitim_uncached_",
    "et2utc_":   "et2utc_uncached_",
    "etcal_":    "etcal_uncached_",
    "zzascii_":  "zzascii_uncached_",
    "zzddhopn_": "zzddhopn_uncached_",
    "zzddhcls_": "zzddhcls_uncached_",
    "trcoff_":   "trcoff_uncached_",
    "outmsg_":   "outmsg_uncached_",
    "gfsstp_":   "gfsstp_uncached_",
    "gfevnt_":   "gfevnt_uncached_",
    "gffove_":   "gffove_uncached_",
    "gfocce_":   "gfocce_uncached_",
    "gfudb_":    "gfudb_uncached_",
    "gfuds_":    "gfuds_uncached_",
}

# Error-reporting state structs pre-allocated in ctx_create() so constructing a
# context and signaling, inspecting, or resetting errors under RETURN requires
# zero heap allocations.
ERROR_PREWARM_FUNCS = frozenset({
    "accept_0_", "erract_", "fndlun_0_", "intstr_", "outmsg_", "prtpkg_0_",
    "putdev_0_", "putlms_0_", "putsms_0_",
    "sigerr_", "trcpkg_0_", "ucase_",
})

# SPICELIB routines completely replaced by runtime/ (no *_uncached_ body emitted).
REPLACED_DEFS = frozenset({
    "dafus_",
    "dpmax_",
    "dpmin_",
    "failed_",
    "getact_",
    "moved_",
    "movei_",
    "putact_",
    "putact_0_",
    "return_",
    "seterr_",
    "seterr_0_",
    "zzctrchk_",
    "zzgfdsps_",
    "zzhashi_",
})

TRACE_GUARD_FUNCS = frozenset({"chkin_", "chkout_"})

PRIMITIVE_TYPES = frozenset({
    "logical", "integer", "doublereal", "real", "char", "shortint",
    "uinteger", "ftnlen", "ftnint", "flag", "logical1", "integer1",
})

IO_STRUCT_TYPES = frozenset({
    "cilist", "icilist", "olist", "cllist", "inlist", "alist",
})

DECL_START_TYPES = (
    PRIMITIVE_TYPES
    | IO_STRUCT_TYPES
    | frozenset({
        "static", "extern", "int", "double", "float", "short", "long",
        "unsigned", "signed", "void", "VOID", "address", "complex",
        "doublecomplex", "struct", "union", "const",
        "S_fp", "U_fp", "L_fp", "D_fp", "I_fp", "R_fp", "C_fp", "Z_fp", "E_fp", "H_fp",
    })
)

FUNC_RET_TYPES = frozenset({
    "int", "VOID", "void", "integer", "logical", "doublereal", "real", "shortint",
})

TOKEN_RE = re.compile(
    r"""
    (?P<PREPROC>^[ \t]*\#[^\n]*(?:\\\n[^\n]*)*)
    | (?P<COMMENT>/\*[\s\S]*?\*/|//[^\n]*)
    | (?P<STRING>"(?:\\.|[^"\\])*")
    | (?P<CHAR>'(?:\\.|[^'\\])*')
    | (?P<IDENT>[A-Za-z_][A-Za-z0-9_]*)
    | (?P<NUMBER>(?:0[xX][0-9a-fA-F]+|\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?[uUlLfF]*)
    | (?P<WS>[ \t\r\n]+)
    | (?P<PUNCT>->|\+\+|--|<<|>>|<=|>=|==|!=|&&|\|\||[+\-*/%&|^!=<>]=|.)
    """,
    re.VERBOSE | re.MULTILINE,
)


@dataclass
class Token:
    kind: str
    text: str


@dataclass
class StateVar:
    ctype: str
    name: str
    dims: str  # e.g. "" or "[10000]" or "[9*12]"
    init: str | None


def tokenize(src: str) -> list[Token]:
    return [Token(m.lastgroup, m.group(0)) for m in TOKEN_RE.finditer(src)]


def next_sig(tokens: list[Token], i: int) -> int:
    n = len(tokens)
    while i < n and tokens[i].kind in ("WS", "COMMENT"):
        i += 1
    return i


def prev_sig(tokens: list[Token], i: int) -> int:
    while i >= 0 and tokens[i].kind in ("WS", "COMMENT"):
        i -= 1
    return i


def find_matching(tokens: list[Token], open_idx: int, open_ch: str, close_ch: str) -> int:
    depth = 0
    n = len(tokens)
    i = open_idx
    while i < n:
        if tokens[i].kind == "PUNCT":
            if tokens[i].text == open_ch:
                depth += 1
            elif tokens[i].text == close_ch:
                depth -= 1
                if depth == 0:
                    return i
        i += 1
    raise ValueError(f"Unmatched {open_ch} at token {open_idx}")


def find_stmt_end(tokens: list[Token], start: int) -> int:
    """Find index of ';' ending a statement at current paren/brace/bracket depth 0."""
    p = b = k = 0
    n = len(tokens)
    i = start
    while i < n:
        if tokens[i].kind == "PUNCT":
            t = tokens[i].text
            if t == "(":
                p += 1
            elif t == ")":
                p -= 1
            elif t == "{":
                b += 1
            elif t == "}":
                b -= 1
            elif t == "[":
                k += 1
            elif t == "]":
                k -= 1
            elif t == ";" and p == 0 and b == 0 and k == 0:
                return i
        i += 1
    raise ValueError(f"Missing ';' starting at token {start}")


def split_top_level_commas(tokens: list[Token]) -> list[list[Token]]:
    parts: list[list[Token]] = []
    cur: list[Token] = []
    p = b = k = 0
    for tok in tokens:
        if tok.kind == "PUNCT":
            t = tok.text
            if t == "(":
                p += 1
            elif t == ")":
                p -= 1
            elif t == "{":
                b += 1
            elif t == "}":
                b -= 1
            elif t == "[":
                k += 1
            elif t == "]":
                k -= 1
            elif t == "," and p == 0 and b == 0 and k == 0:
                parts.append(cur)
                cur = []
                continue
        cur.append(tok)
    if cur:
        parts.append(cur)
    return parts


def render(tokens: list[Token]) -> str:
    return "".join(t.text for t in tokens)


def parse_static_decl(stmt_tokens: list[Token]) -> tuple[str, list[StateVar]]:
    """Parse `static <ctype> decl1, decl2;` into (ctype, [StateVar, ...])."""
    i = next_sig(stmt_tokens, 0)
    assert stmt_tokens[i].text == "static"
    i = next_sig(stmt_tokens, i + 1)
    ctype = stmt_tokens[i].text
    rest = stmt_tokens[i + 1 : -1]  # strip trailing ';'

    out: list[StateVar] = []
    for part in split_top_level_commas(rest):
        # Split on first top-level '='
        eq_idx = None
        p = b = k = 0
        for idx, tok in enumerate(part):
            if tok.kind == "PUNCT":
                if tok.text == "(":
                    p += 1
                elif tok.text == ")":
                    p -= 1
                elif tok.text == "{":
                    b += 1
                elif tok.text == "}":
                    b -= 1
                elif tok.text == "[":
                    k += 1
                elif tok.text == "]":
                    k -= 1
                elif tok.text == "=" and p == 0 and b == 0 and k == 0:
                    eq_idx = idx
                    break
        lhs = part[:eq_idx] if eq_idx is not None else part
        init = render(part[eq_idx + 1 :]).strip() if eq_idx is not None else None

        # Extract name and optional dims from lhs
        li = next_sig(lhs, 0)
        name = lhs[li].text
        dims = render(lhs[li + 1 :]).strip()
        # Strip inline f2c comments like /* was [5][100000] */ from dims
        dims = re.sub(r"/\*.*?\*/", "", dims, flags=re.S).strip()
        out.append(StateVar(ctype=ctype, name=name, dims=dims, init=init))
    return ctype, out


def is_zero_init(init: str | None) -> bool:
    if init is None:
        return True
    s = init.strip()
    return s in ("0", "0.", "0.0", "0.f", "FALSE_", "(0)")


# C standard library and Windows SDK macro names that cannot safely appear as
# struct member identifiers (e.g., MSVC defines stdout as (__acrt_iob_func(1))
# and rpcndr.h defines small as char).
MACRO_COLLIDING_FIELDS = frozenset({
    "stdin", "stdout", "stderr", "errno",
    "small", "near", "far", "interface", "min", "max",
})


def safe_field_name(name: str) -> str:
    return f"f_{name}" if name in MACRO_COLLIDING_FIELDS else name


def emit_state_struct_and_init(func_name: str, state_vars: list[StateVar]) -> tuple[str, str]:
    """Return (struct_def_for_header, init_func_for_c)."""
    fields = []
    for sv in state_vars:
        fname = safe_field_name(sv.name)
        fields.append(f"    {sv.ctype} {fname}{sv.dims};")
    struct_def = (
        f"struct spice_state_{func_name} {{\n"
        + "\n".join(fields)
        + "\n};\n"
    )

    init_body = []
    for sv in state_vars:
        if is_zero_init(sv.init):
            continue
        fname = safe_field_name(sv.name)
        if sv.dims:
            init_body.append(f"    {{ static const {sv.ctype} init_{fname}{sv.dims} = {sv.init};")
            init_body.append(f"      memcpy(s->{fname}, init_{fname}, sizeof(s->{fname})); }}")
        else:
            init_body.append(f"    s->{fname} = {sv.init};")

    if func_name in ERROR_PREWARM_FUNCS:
        init_lines = [
            f"int spice_prewarm_{func_name}(SpiceContext *spice_ctx__)",
            "{",
            f"    if (spice_ctx__->s_{func_name}) return 0;",
            f"    struct spice_state_{func_name} *s = (struct spice_state_{func_name} *)calloc(1, sizeof(*s));",
            "    if (!s) return -1;",
            *init_body,
            f"    spice_ctx__->s_{func_name} = s;",
            "    return 0;",
            "}",
            f"static struct spice_state_{func_name} *spice_init_{func_name}(SpiceContext *spice_ctx__)",
            "{",
            f"    if (spice_prewarm_{func_name}(spice_ctx__) != 0) abort();",
            f"    return spice_ctx__->s_{func_name};",
            "}",
        ]
    else:
        init_lines = [
            f"static struct spice_state_{func_name} *spice_init_{func_name}(SpiceContext *spice_ctx__)",
            "{",
            f"    struct spice_state_{func_name} *s = (struct spice_state_{func_name} *)calloc(1, sizeof(*s));",
            "    if (!s) abort();",
            *init_body,
            f"    spice_ctx__->s_{func_name} = s;",
            "    return s;",
            "}",
        ]
    return struct_def, "\n".join(init_lines) + "\n\n"


def inject_ctx_in_proto_params(param_tokens: list[Token], is_definition: bool) -> str:
    """Turn `(void)` or `(int a, ...)` into `(SpiceContext *spice_ctx__, ...)`.

    Preserve unprototyped K&R `()` on `extern` declarations (emitted by f2c for
    `EXTERNAL` symbols passed as function pointers) so they stay compatible
    with the full prototypes in `spice_spicelib_decls.h`.
    """
    inner = render(param_tokens).strip()
    if not is_definition and inner == "":
        return ""
    arg = "SpiceContext *spice_ctx__" if is_definition else "SpiceContext *"
    if inner in ("", "void"):
        return arg
    return f"{arg}, {inner}"


def rewrite_proto_decl(
    stmt_tokens: list[Token],
    ctx_funcs: frozenset[str],
    defined_funcs: frozenset[str],
) -> str:
    """Inject `SpiceContext *` into function prototypes in an extern/builtin decl."""
    out: list[str] = []
    i = 0
    n = len(stmt_tokens)
    while i < n:
        tok = stmt_tokens[i]
        if tok.kind == "IDENT" and tok.text in ctx_funcs:
            j = next_sig(stmt_tokens, i + 1)
            if j < n and stmt_tokens[j].kind == "PUNCT" and stmt_tokens[j].text == "(":
                close = find_matching(stmt_tokens, j, "(", ")")
                params_str = inject_ctx_in_proto_params(stmt_tokens[j + 1 : close], is_definition=False)
                callee = f"sctx_{tok.text}" if tok.text in defined_funcs else tok.text
                out.append(callee)
                out.append(f"({params_str})")
                i = close + 1
                continue
        out.append(tok.text)
        i += 1
    return "".join(out)


def rewrite_preproc_line(line: str, state_names: set[str]) -> str:
    """Rewrite hoisted state variable references inside `#define` lines (e.g. EQUIVALENCE)."""
    if not line.lstrip().startswith("#define"):
        return line
    m = re.match(r"^([ \t]*#define[ \t]+[A-Za-z_]\w*[ \t]+)(.*)$", line, re.S)
    if not m:
        return line
    head, body = m.group(1), m.group(2)
    body_toks = tokenize(body)
    out = []
    for idx, tok in enumerate(body_toks):
        if tok.kind == "IDENT" and tok.text in state_names:
            p = prev_sig(body_toks, idx - 1)
            if p < 0 or body_toks[p].text not in (".", "->"):
                out.append(f"S__->{safe_field_name(tok.text)}")
                continue
        out.append(tok.text)
    return head + "".join(out)


def rewrite_exec_tokens(
    tokens: list[Token],
    state_names: set[str],
    ctx_funcs: frozenset[str],
    defined_funcs: frozenset[str],
    file_consts: dict[str, str],
) -> str:
    out: list[str] = []
    i = 0
    n = len(tokens)
    while i < n:
        tok = tokens[i]

        # 1. Preprocessor line inside body (e.g. #undef)
        if tok.kind == "PREPROC":
            out.append(rewrite_preproc_line(tok.text, state_names))
            i += 1
            continue

        # 2. Address of file-scope static const literal: &c__1 -> ((integer *)&c__1)
        if tok.kind == "PUNCT" and tok.text == "&":
            j = next_sig(tokens, i + 1)
            if j < n and tokens[j].kind == "IDENT" and tokens[j].text in file_consts:
                # Ensure not binary bitwise '&' (check previous sig token)
                p = prev_sig(tokens, i - 1)
                is_unary = p < 0 or (
                    tokens[p].kind == "PUNCT"
                    and tokens[p].text not in (")", "]", "++", "--")
                ) or (tokens[p].kind == "IDENT" and tokens[p].text == "return")
                if is_unary:
                    ctype = file_consts[tokens[j].text]
                    out.append(f"(({ctype} *)&{tokens[j].text})")
                    i = j + 1
                    continue

        # 3. Function-pointer call: (*fp)(...) -> (*fp)(spice_ctx__, ...)
        if tok.kind == "PUNCT" and tok.text == "(":
            j1 = next_sig(tokens, i + 1)
            if j1 < n and tokens[j1].kind == "PUNCT" and tokens[j1].text == "*":
                j2 = next_sig(tokens, j1 + 1)
                if j2 < n and tokens[j2].kind == "IDENT":
                    j3 = next_sig(tokens, j2 + 1)
                    if j3 < n and tokens[j3].kind == "PUNCT" and tokens[j3].text == ")":
                        j4 = next_sig(tokens, j3 + 1)
                        if j4 < n and tokens[j4].kind == "PUNCT" and tokens[j4].text == "(":
                            fn_name = tokens[j2].text
                            if fn_name in state_names:
                                fn_expr = f"S__->{safe_field_name(fn_name)}"
                            else:
                                fn_expr = fn_name
                            k = next_sig(tokens, j4 + 1)
                            if k < n and tokens[k].kind == "PUNCT" and tokens[k].text == ")":
                                out.append(f"(*{fn_expr})(spice_ctx__)")
                                i = k + 1
                            else:
                                out.append(f"(*{fn_expr})(spice_ctx__, ")
                                i = j4 + 1
                            continue

        # 4. Direct call to a context-taking function
        if tok.kind == "IDENT" and tok.text in ctx_funcs:
            callee = f"sctx_{tok.text}" if tok.text in defined_funcs else tok.text
            j = next_sig(tokens, i + 1)
            if j < n and tokens[j].kind == "PUNCT" and tokens[j].text == "(":
                p = prev_sig(tokens, i - 1)
                if p < 0 or tokens[p].text not in (".", "->"):
                    if tok.text in TRACE_GUARD_FUNCS:
                        close = find_matching(tokens, j, "(", ")")
                        inner_rewritten = rewrite_exec_tokens(
                            tokens[j + 1 : close], state_names, ctx_funcs, defined_funcs, file_consts
                        )
                        out.append(
                            f"((spice_ctx__->trace_off) ? 0 : {callee}(spice_ctx__, {inner_rewritten}))"
                        )
                        i = close + 1
                        continue
                    k = next_sig(tokens, j + 1)
                    if k < n and tokens[k].kind == "PUNCT" and tokens[k].text == ")":
                        out.append(f"{callee}(spice_ctx__)")
                        i = k + 1
                    else:
                        out.append(f"{callee}(spice_ctx__, ")
                        i = j + 1
                    continue
            elif tok.text in defined_funcs:
                # Function-pointer reference passed as EXTERNAL callback (e.g. `(U_fp)gfstep_`)
                p = prev_sig(tokens, i - 1)
                if p < 0 or tokens[p].text not in (".", "->"):
                    out.append(callee)
                    i += 1
                    continue

        # 5. Reference to a hoisted state variable
        if tok.kind == "IDENT" and tok.text in state_names:
            p = prev_sig(tokens, i - 1)
            nxt = next_sig(tokens, i + 1)
            is_member = p >= 0 and tokens[p].kind == "PUNCT" and tokens[p].text in (".", "->")
            # A C goto label is only at statement start (after ';', '{', '}', or ':')
            is_label = (
                nxt < n
                and tokens[nxt].kind == "PUNCT"
                and tokens[nxt].text == ":"
                and (p < 0 or tokens[p].text in (";", "{", "}", ":"))
            )
            if not is_member and not is_label:
                out.append(f"S__->{safe_field_name(tok.text)}")
                i += 1
                continue

        out.append(tok.text)
        i += 1
    return "".join(out)


def collect_defined_functions(c_files: list[Path]) -> set[str]:
    defined: set[str] = set()
    for cf in c_files:
        tokens = tokenize(cf.read_text(encoding="utf-8", errors="replace"))
        i = 0
        n = len(tokens)
        while i < n:
            if tokens[i].kind == "IDENT" and tokens[i].text in FUNC_RET_TYPES:
                j = next_sig(tokens, i + 1)
                if j < n and tokens[j].kind == "IDENT":
                    k = next_sig(tokens, j + 1)
                    if k < n and tokens[k].kind == "PUNCT" and tokens[k].text == "(":
                        close = find_matching(tokens, k, "(", ")")
                        after = next_sig(tokens, close + 1)
                        if after < n and tokens[after].kind == "PUNCT" and tokens[after].text == "{":
                            defined.add(tokens[j].text)
                            i = find_matching(tokens, after, "{", "}") + 1
                            continue
            i += 1
    return defined


def transform_file(
    src_path: Path,
    ctx_funcs: frozenset[str],
    defined_funcs: frozenset[str],
) -> tuple[str, list[tuple[str, str]], list[str]]:
    """Transform one f2c-generated C file.

    Returns (transformed_c, [(func_name, struct_def), ...], [func_proto, ...]).
    """
    src = src_path.read_text(encoding="utf-8", errors="replace")
    tokens = tokenize(src)
    n = len(tokens)

    file_consts: dict[str, str] = {}
    state_structs: list[tuple[str, str]] = []
    func_protos: list[str] = []
    out: list[str] = []

    i = 0
    while i < n:
        tok = tokens[i]

        # Replace #include "f2c.h"
        if tok.kind == "PREPROC" and '"f2c.h"' in tok.text:
            out.append('#include "spice_ctx_internal.h"\n#undef stdin\n#undef stdout\n#undef stderr')
            i += 1
            continue

        # File-scope static constants (Table of constant values)
        if tok.kind == "IDENT" and tok.text == "static":
            end = find_stmt_end(tokens, i)
            stmt = tokens[i : end + 1]
            # Parse `static <type> <name> = ...;`
            t_idx = next_sig(stmt, 1)
            n_idx = next_sig(stmt, t_idx + 1)
            ctype = stmt[t_idx].text
            cname = stmt[n_idx].text
            file_consts[cname] = ctype
            out.append("static const " + render(stmt[t_idx:]))
            i = end + 1
            continue

        # Top-level function definition
        if tok.kind == "IDENT" and tok.text in FUNC_RET_TYPES:
            j = next_sig(tokens, i + 1)
            if j < n and tokens[j].kind == "IDENT":
                k = next_sig(tokens, j + 1)
                if k < n and tokens[k].kind == "PUNCT" and tokens[k].text == "(":
                    close_paren = find_matching(tokens, k, "(", ")")
                    open_brace = next_sig(tokens, close_paren + 1)
                    if open_brace < n and tokens[open_brace].kind == "PUNCT" and tokens[open_brace].text == "{":
                        close_brace = find_matching(tokens, open_brace, "{", "}")
                        ret_type = tok.text
                        func_name = tokens[j].text
                        param_slice = tokens[k + 1 : close_paren]
                        params_str = inject_ctx_in_proto_params(
                            param_slice, is_definition=True
                        )
                        proto_params = inject_ctx_in_proto_params(
                            param_slice, is_definition=False
                        )

                        if func_name in REPLACED_DEFS:
                            func_protos.append(f"extern {ret_type} sctx_{func_name}({proto_params});")
                            out.append(f"/* {func_name} is implemented directly in runtime/ */\n")
                            i = close_brace + 1
                            continue

                        emitted_name = f"sctx_{INTERCEPTED_DEFS.get(func_name, func_name)}"
                        func_protos.append(f"extern {ret_type} {emitted_name}({proto_params});")
                        if func_name in INTERCEPTED_DEFS:
                            func_protos.append(f"extern {ret_type} sctx_{func_name}({proto_params});")

                        # Parse declaration block inside function body
                        body = tokens[open_brace + 1 : close_brace]
                        bi = 0
                        bn = len(body)
                        state_vars: list[StateVar] = []
                        decl_chunks: list[str] = []
                        preproc_in_decls: list[tuple[int, str]] = []

                        while bi < bn:
                            if body[bi].kind in ("WS", "COMMENT"):
                                decl_chunks.append(body[bi].text)
                                bi += 1
                                continue
                            if body[bi].kind == "PREPROC":
                                preproc_in_decls.append((len(decl_chunks), body[bi].text))
                                decl_chunks.append(body[bi].text)
                                bi += 1
                                continue
                            if body[bi].kind == "IDENT" and body[bi].text in DECL_START_TYPES:
                                # Check it's not a label like `int:` (impossible) or assignment
                                # Note: in f2c, an identifier matching a type name at start of stmt
                                # is always a declaration unless followed by '=' or '[' or '('.
                                nxt = next_sig(body, bi + 1)
                                if nxt < bn and body[nxt].kind == "PUNCT" and body[nxt].text in ("=", "[", "(", ";"):
                                    break
                                end = find_stmt_end(body, bi)
                                stmt = body[bi : end + 1]
                                first_word = stmt[0].text
                                if first_word == "static":
                                    t_idx = next_sig(stmt, 1)
                                    t_word = stmt[t_idx].text
                                    n_idx = next_sig(stmt, t_idx + 1)
                                    n_word = stmt[n_idx].text if n_idx < len(stmt) else ""
                                    if t_word == "char" and n_word.startswith("fmt_"):
                                        decl_chunks.append("static const " + render(stmt[t_idx:]))
                                    elif t_word in IO_STRUCT_TYPES:
                                        # Drop static -> stack-local cilist
                                        decl_chunks.append(render(stmt[t_idx:]))
                                    elif t_word in PRIMITIVE_TYPES:
                                        _, parsed = parse_static_decl(stmt)
                                        state_vars.extend(parsed)
                                    else:
                                        raise ValueError(
                                            f"Unexpected static declaration in {src_path.name}:{func_name}: {render(stmt)[:80]}"
                                        )
                                else:
                                    # Rewrite extern / builtin prototypes inside decls
                                    decl_chunks.append(rewrite_proto_decl(stmt, ctx_funcs, defined_funcs))
                                bi = end + 1
                                continue
                            # First executable statement reached
                            break

                        state_names = {sv.name for sv in state_vars}
                        # Rewrite any #define inside declaration block that references hoisted vars
                        for chunk_idx, line in preproc_in_decls:
                            decl_chunks[chunk_idx] = rewrite_preproc_line(line, state_names)

                        init_func_code = ""
                        if state_vars:
                            struct_def, init_func_code = emit_state_struct_and_init(func_name, state_vars)
                            state_structs.append((func_name, struct_def))

                        exec_code = rewrite_exec_tokens(
                            body[bi:], state_names, ctx_funcs, defined_funcs, file_consts
                        )

                        if init_func_code:
                            out.append(init_func_code)
                        if func_name in INTERCEPTED_DEFS:
                            out.append(f"extern {ret_type} sctx_{func_name}({proto_params});\n")
                        out.append(f"{ret_type} {emitted_name}({params_str})\n{{\n")
                        out.append("".join(decl_chunks))
                        if state_vars:
                            out.append(
                                f"\n    struct spice_state_{func_name} *S__ = spice_ctx__->s_{func_name};\n"
                                f"    if (!S__) S__ = spice_init_{func_name}(spice_ctx__);\n"
                            )
                        out.append(exec_code)
                        out.append("}")
                        i = close_brace + 1
                        continue

        out.append(tok.text)
        i += 1

    return "".join(out), state_structs, func_protos


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--input-dir", type=Path, required=True, help="Directory of f2c -a -A .c files")
    ap.add_argument("--output-dir", type=Path, required=True, help="Output directory for generated C & headers")
    ap.add_argument("--files", nargs="*", help="Optional subset of .c filenames to transform")
    args = ap.parse_args()

    all_c_files = sorted(args.input_dir.glob("*.c"))
    if not all_c_files:
        raise SystemExit(f"No .c files found in {args.input_dir}")

    # Always scan all files to build complete defined-function catalog
    defined_funcs = frozenset(collect_defined_functions(all_c_files))
    ctx_funcs = frozenset(defined_funcs | STATEFUL_F2C_IO | OS_EXTERNS)

    target_files = (
        [args.input_dir / name for name in args.files]
        if args.files
        else all_c_files
    )

    src_out = args.output_dir / "src"
    inc_out = args.output_dir / "include"
    src_out.mkdir(parents=True, exist_ok=True)
    inc_out.mkdir(parents=True, exist_ok=True)

    all_structs: list[tuple[str, str]] = []
    all_protos: list[str] = []

    for cf in target_files:
        code, structs, protos = transform_file(cf, ctx_funcs, defined_funcs)
        (src_out / cf.name).write_text(code, encoding="utf-8")
        all_structs.extend(structs)
        all_protos.extend(protos)

    # Emit spice_ctx_slots.h
    slot_lines = [
        "#ifndef SPICE_CTX_SLOTS_H",
        "#define SPICE_CTX_SLOTS_H",
        "",
        "/* Auto-generated by translator/hoist_context.py — do not edit. */",
        "",
    ]
    for _fname, sdef in all_structs:
        slot_lines.append(sdef)

    slot_lines.append("#define SPICE_CTX_STATE_FIELDS \\")
    for fname, _sdef in all_structs:
        slot_lines.append(f"    struct spice_state_{fname} *s_{fname}; \\")
    slot_lines.append("    int spice_ctx_slots_end__;")
    slot_lines.append("")
    slot_lines.append("#define SPICE_CTX_FREE_SLOTS(ctx) do { \\")
    for fname, _sdef in all_structs:
        slot_lines.append(f"    free((ctx)->s_{fname}); (ctx)->s_{fname} = NULL; \\")
    slot_lines.append("} while (0)")
    slot_lines.append("")
    slot_lines.append("#define SPICE_CTX_CLONE_SLOTS(dst, src, clone_fn, fail_label) do { \\")
    for fname, _sdef in all_structs:
        slot_lines.append(
            f"    if ((src)->s_{fname}) {{ "
            f"(dst)->s_{fname} = (struct spice_state_{fname} *)(clone_fn)((src)->s_{fname}, sizeof(*(src)->s_{fname})); "
            f"if (!(dst)->s_{fname}) goto fail_label; }} \\"
        )
    slot_lines.append("} while (0)")
    slot_lines.append("")
    prewarm_names = [fname for fname, _sdef in all_structs if fname in ERROR_PREWARM_FUNCS]
    for fname in prewarm_names:
        slot_lines.append(f"extern int spice_prewarm_{fname}(SpiceContext *ctx);")
    slot_lines.append("#define SPICE_CTX_PREWARM_ERROR_SLOTS(ctx, fail_label) do { \\")
    for fname in prewarm_names:
        slot_lines.append(f"    if (spice_prewarm_{fname}((ctx)) != 0) goto fail_label; \\")
    slot_lines.append("} while (0)")
    slot_lines.append("")
    slot_lines.append("#endif /* SPICE_CTX_SLOTS_H */")
    (inc_out / "spice_ctx_slots.h").write_text("\n".join(slot_lines) + "\n", encoding="utf-8")

    # Emit spice_spicelib_decls.h
    decl_lines = [
        "#ifndef SPICE_SPICELIB_DECLS_H",
        "#define SPICE_SPICELIB_DECLS_H",
        "",
        "/* Auto-generated prototypes for all translated SPICELIB routines. */",
        "",
        *sorted(set(all_protos)),
        "",
        "#endif /* SPICE_SPICELIB_DECLS_H */",
    ]
    (inc_out / "spice_spicelib_decls.h").write_text("\n".join(decl_lines) + "\n", encoding="utf-8")

    print(
        f"Transformed {len(target_files)} files: "
        f"{len(all_protos)} declarations, {len(all_structs)} lazy state structs."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
