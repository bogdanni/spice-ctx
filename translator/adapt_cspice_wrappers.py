#!/usr/bin/env python3
"""Transform upstream NAIF CSPICE hand-written C wrappers (*_c.c, *_pl02.c, zz*.c)
into an explicit-context, zero-TLS C API (`spice_<name>(SpiceContext *ctx, ...)`).

Design invariants:
  1. Zero writable globals and zero thread-local storage (TLS) in every generated
     wrapper object file.
  2. Every public CSPICE function (`foo_c` -> `spice_foo`, `*_pl02` -> `spice_*_pl02`)
     takes `SpiceContext *spice_ctx__` as its first parameter and is exported via
     `SPICE_CTX_API`.
  3. Every internal helper (`zzalloc`, `zzerror`, `zzerrorinit`, `zzfcstring`,
     `zzad*_c`, `zzsynccl_c`, etc.) also threads `SpiceContext *spice_ctx__` explicitly.
  4. The 4 mutable wrapper statics (`tkvrsn_c`, `zzalloc`, `zzerror`, `zzerrorinit`)
     are hoisted onto `SpiceContext`; the 9 math-constant wrappers (`pi`, `twopi`,
     `halfpi`, `dpr`, `rpd`, `dpmax`, `dpmin`, `intmax`, `intmin`) return pure
     compile-time constants; GF callback pointers take `SpiceContext *` first.
"""

from __future__ import annotations

import argparse
import re
from pathlib import Path

from hoist_context import (
    OS_EXTERNS,
    STATEFUL_F2C_IO,
    Token,
    collect_defined_functions,
    find_matching,
    find_stmt_end,
    next_sig,
    prev_sig,
    render,
    tokenize,
)

# Files in cspice/src/cspice replaced by SPICELIB .f or runtime/
SKIP_FILES = frozenset({
    "byebye.c", "dpmax.c", "dpmin.c", "intmax.c", "intmin.c", "moved.c",
    "zzcputim.c", "zzgfdsps.c",
    "zzadsave_c.c", "zzgfsavh_c.c", "gfinth_c.c", "zzgetcml_c.c",
    "err.c", "getenv_.c", "inquire.c", "rsfe.c", "s_rnge.c",
})

# Declarations in SpiceZpr.h that are NOT exported as public spice_* functions
SKIP_ZPR_DECLS = frozenset({
    "dpmax_", "dpmin_", "intmax_", "intmin_", "moved_",
    "prefix_c",  # declared in upstream SpiceZpr.h but never defined in CSPICE N0067
    "zzsynccl_c", "zzgetcml_c", "zzgfgeth_c", "zzgfsavh_c",
})

# Internal runtime-provided helpers (in runtime/gf_sync.c) that take SpiceContext *
RUNTIME_INTERNAL_FUNCS = frozenset({
    "zzadsave_c", "zzadget_c", "zzgetcml_c", "zzgfgeth_c", "zzgfsavh_c",
})

# Public runtime-provided functions (in runtime/gf_sync.c)
RUNTIME_PUBLIC_FUNCS = frozenset({
    "gfinth_c",
})

# The 8 Fortran-to-C GF callback adapters
ADAPTER_FUNCS = frozenset({
    "zzadbail_c", "zzadfunc_c", "zzadqdec_c", "zzadrefn_c",
    "zzadrepf_c", "zzadrepi_c", "zzadrepu_c", "zzadstep_c",
})

# Pure compile-time constant replacements (zero static state)
CONST_WRAPPER_BODIES: dict[str, tuple[str, str]] = {
    "dpmax_c":  ("SpiceDouble", "return (SpiceDouble)DBL_MAX;"),
    "dpmin_c":  ("SpiceDouble", "return -(SpiceDouble)DBL_MAX;"),
    "intmax_c": ("SpiceInt",    "return (SpiceInt)INT32_MAX;"),
    "intmin_c": ("SpiceInt",    "return (SpiceInt)INT32_MIN;"),
    "pi_c":     ("SpiceDouble", "return 3.14159265358979323846;"),
    "twopi_c":  ("SpiceDouble", "return 2.0 * 3.14159265358979323846;"),
    "halfpi_c": ("SpiceDouble", "return 0.5 * 3.14159265358979323846;"),
    "dpr_c":    ("SpiceDouble", "return 180.0 / 3.14159265358979323846;"),
    "rpd_c":    ("SpiceDouble", "return 3.14159265358979323846 / 180.0;"),
}

# Public type/struct/constant headers installed alongside api/spice_ctx.h
PUBLIC_CSPICE_TYPE_HEADERS = (
    "SpiceZpl.h",
    "SpiceZdf.h",
    "SpiceErr.h",
    "SpiceEK.h",
    "SpiceEll.h",
    "SpiceFrm.h",
    "SpiceCel.h",
    "SpiceCK.h",
    "SpicePln.h",
    "SpiceSCLK.h",
    "SpiceSPK.h",
    "SpiceGF.h",
    "SpiceOccult.h",
    "SpiceDAS.h",
    "SpiceDLA.h",
    "SpiceDSK.h",
    "SpiceDtl.h",
    "SpiceSrf.h",
    "SpiceOsc.h",
)

# Callback function pointer parameter names in GF / uddc / uddf prototypes & definitions
GF_CALLBACK_PARAM_NAMES = frozenset({
    "udstep", "udrefn", "udrepi", "udrepu", "udrepf", "udbail",
    "udfuns", "udfunb", "udfunc",
})


def is_handwritten_wrapper(path: Path) -> bool:
    if path.name in SKIP_FILES:
        return False
    head = path.read_text(encoding="utf-8", errors="replace")[:400]
    if "translated by f2c" in head:
        return False
    return (
        path.stem.endswith("_c")
        or "SpiceUsr.h" in head
        or "SpiceZfc.h" in head
        or "SpiceZmc.h" in head
        or "SpiceZst.h" in head
        or "-Procedure" in head
    )


def public_spice_name(cspice_name: str) -> str:
    if cspice_name.endswith("_c"):
        return f"spice_{cspice_name[:-2]}"
    return f"spice_{cspice_name}"


def prepend_ctx_param(inner_str: str, param_decl: str) -> str:
    s = inner_str.strip()
    if s in ("", "void"):
        return param_decl
    return f"{param_decl}, {inner_str}"


def inject_ctx_into_fnptr_params(tokens: list[Token]) -> list[Token]:
    """Inside a parameter list or declaration, prepend `SpiceContext *` to every
    nested function-pointer parameter list like `void (*name)(...)` or `void (*)(...)`."""
    out: list[Token] = []
    i = 0
    n = len(tokens)
    while i < n:
        if tokens[i].kind == "PUNCT" and tokens[i].text == "(":
            p = prev_sig(tokens, i - 1)
            is_fnptr_type = (
                p >= 0 and tokens[p].kind == "IDENT" and tokens[p].text in ("void", "SpiceBoolean")
            )
            j1 = next_sig(tokens, i + 1)
            if is_fnptr_type and j1 < n and tokens[j1].kind == "PUNCT" and tokens[j1].text == "*":
                # Match `(*)` or `(*ident)` followed by `(...)`
                j2 = next_sig(tokens, j1 + 1)
                if j2 < n and tokens[j2].kind == "IDENT":
                    j3 = next_sig(tokens, j2 + 1)
                else:
                    j3 = j2
                if j3 < n and tokens[j3].kind == "PUNCT" and tokens[j3].text == ")":
                    j4 = next_sig(tokens, j3 + 1)
                    if j4 < n and tokens[j4].kind == "PUNCT" and tokens[j4].text == "(":
                        close = find_matching(tokens, j4, "(", ")")
                        inner_toks = inject_ctx_into_fnptr_params(tokens[j4 + 1 : close])
                        inner_str = render(inner_toks)
                        new_inner = prepend_ctx_param(inner_str, "SpiceContext *")
                        out.extend(tokens[i : j4 + 1])
                        out.append(Token("IDENT", new_inner))
                        out.append(tokens[close])
                        i = close + 1
                        continue
        out.append(tokens[i])
        i += 1
    return out


def collect_wrapper_defs(wrapper_files: list[Path]) -> set[str]:
    defs: set[str] = set()
    for p in wrapper_files:
        toks = tokenize(p.read_text(encoding="utf-8", errors="replace"))
        depth = 0
        i = 0
        n = len(toks)
        while i < n:
            if toks[i].kind == "PUNCT" and toks[i].text == "{":
                depth += 1
            elif toks[i].kind == "PUNCT" and toks[i].text == "}":
                depth -= 1
            elif depth == 0 and toks[i].kind == "IDENT":
                j = next_sig(toks, i + 1)
                if j < n and toks[j].kind == "PUNCT" and toks[j].text == "(":
                    c = find_matching(toks, j, "(", ")")
                    a = next_sig(toks, c + 1)
                    if a < n and toks[a].kind == "PUNCT" and toks[a].text == "{":
                        defs.add(toks[i].text)
                        i = find_matching(toks, a, "{", "}") + 1
                        continue
            i += 1
    return defs


def collect_public_api_map(zpr_path: Path, hw_defs: set[str]) -> dict[str, str]:
    zpr_nc = re.sub(r"/\*[\s\S]*?\*/|//[^\n]*", "", zpr_path.read_text(encoding="utf-8", errors="replace"))
    zpr_fns = set(
        re.findall(
            r"(?m)^[ \t]*(?:extern[ \t]+)?(?:const[ \t]+)?(?:Spice\w+|ConstSpice\w+|void|int|char|double|float)[ \t*]+([A-Za-z_]\w*)[ \t]*\(",
            zpr_nc,
        )
    )
    pub_map: dict[str, str] = {}
    for fn in sorted(zpr_fns):
        if fn in SKIP_ZPR_DECLS:
            continue
        if fn in hw_defs or fn in RUNTIME_PUBLIC_FUNCS:
            pub_map[fn] = public_spice_name(fn)
    return pub_map


def _rewrite_returns(body_tokens: list[Token], epilogue: str) -> list[Token]:
    out: list[Token] = []
    i = 0
    n = len(body_tokens)
    while i < n:
        bt = body_tokens[i]
        if bt.kind == "IDENT" and bt.text == "return":
            end = find_stmt_end(body_tokens, i)
            out.append(Token("IDENT", f"{{ {epilogue} "))
            out.extend(body_tokens[i : end + 1])
            out.append(Token("IDENT", " }"))
            i = end + 1
            continue
        out.append(bt)
        i += 1
    return out


def rewrite_calls_in_tokens(
    tokens: list[Token],
    spicelib_funcs: frozenset[str],
    defined_spicelib: frozenset[str],
    public_map: dict[str, str],
    internal_map: dict[str, str],
    ctx_expr: str = "spice_ctx__",
    rewrite_fnptr_refs: bool = True,
) -> str:
    """Rewrite calls to SPICELIB routines and CSPICE wrappers/helpers to pass `ctx_expr`."""
    all_wrapper = set(public_map) | set(internal_map)
    out: list[str] = []
    i = 0
    n = len(tokens)
    while i < n:
        tok = tokens[i]

        # Direct call or reference to a SPICELIB routine (`foo_`)
        if tok.kind == "IDENT" and tok.text in spicelib_funcs:
            callee = f"sctx_{tok.text}" if tok.text in defined_spicelib else tok.text
            j = next_sig(tokens, i + 1)
            if j < n and tokens[j].kind == "PUNCT" and tokens[j].text == "(":
                p = prev_sig(tokens, i - 1)
                is_member = p >= 0 and tokens[p].kind == "PUNCT" and tokens[p].text in (".", "->")
                is_decl = p >= 0 and tokens[p].kind == "IDENT" and tokens[p].text in (
                    "int", "void", "VOID", "integer", "logical", "doublereal", "real", "shortint", "extern",
                )
                if is_decl:
                    close = find_matching(tokens, j, "(", ")")
                    inner = render(tokens[j + 1 : close]).strip()
                    out.append(f"{callee}({prepend_ctx_param(inner, 'SpiceContext *')})")
                    i = close + 1
                    continue
                if not is_member:
                    k = next_sig(tokens, j + 1)
                    if k < n and tokens[k].kind == "PUNCT" and tokens[k].text == ")":
                        out.append(f"{callee}({ctx_expr})")
                        i = k + 1
                    else:
                        out.append(f"{callee}({ctx_expr}, ")
                        i = j + 1
                    continue

        # Direct call or function-pointer reference to a CSPICE wrapper/helper
        if tok.kind == "IDENT" and tok.text in all_wrapper:
            callee = public_map.get(tok.text) or internal_map[tok.text]
            p = prev_sig(tokens, i - 1)
            is_member = p >= 0 and tokens[p].kind == "PUNCT" and tokens[p].text in (".", "->")
            j = next_sig(tokens, i + 1)
            if not is_member and j < n and tokens[j].kind == "PUNCT" and tokens[j].text == "(":
                if tok.text in ("chkin_c", "chkout_c") and ctx_expr == "spice_ctx__":
                    close = find_matching(tokens, j, "(", ")")
                    inner = rewrite_calls_in_tokens(
                        tokens[j + 1 : close],
                        spicelib_funcs,
                        defined_spicelib,
                        public_map,
                        internal_map,
                        ctx_expr=ctx_expr,
                        rewrite_fnptr_refs=rewrite_fnptr_refs,
                    )
                    out.append(f"(({ctx_expr}->trace_off) ? (void)0 : {callee}({ctx_expr}, {inner}))")
                    i = close + 1
                    continue
                k = next_sig(tokens, j + 1)
                if k < n and tokens[k].kind == "PUNCT" and tokens[k].text == ")":
                    out.append(f"{callee}({ctx_expr})")
                    i = k + 1
                else:
                    out.append(f"{callee}({ctx_expr}, ")
                    i = j + 1
                continue
            if rewrite_fnptr_refs and not is_member and (tok.text in public_map or tok.text in ADAPTER_FUNCS):
                out.append(callee)
                i += 1
                continue

        out.append(tok.text)
        i += 1
    return "".join(out)


def rewrite_adapter_body(fn_name: str, tokens: list[Token]) -> list[Token]:
    """Inside zzad*_c bodies:
    - fix zzadrepi_c's upstream ConstSpiceCell* -> SpiceCell* function-pointer mismatch
    - initialize bool_loc and check failed() in zzadqdec_c
    - prepend `SpiceContext *` to `fPtr` / `fPtr2` function-pointer declarations & casts
    - pass `spice_ctx__` into `(*fPtr)(...)` invocations
    - maintain `spice_ctx__->gf_cb_depth` across every return path.
    """
    if fn_name == "zzadrepi_c":
        body_str = render(tokens).replace("ConstSpiceCell", "SpiceCell")
        tokens = tokenize(body_str)
    elif fn_name == "zzadqdec_c":
        body_str = render(tokens)
        body_str = re.sub(
            r"SpiceBoolean\s+bool_loc\s*;",
            "SpiceBoolean       bool_loc = SPICEFALSE;",
            body_str,
        )
        body_str = re.sub(
            r"\*xbool\s*=\s*\(\s*logical\s*\)\s*bool_loc\s*;",
            "*xbool = failed_c() ? FALSE_ : (logical) bool_loc;",
            body_str,
        )
        tokens = tokenize(body_str)

    tokens = inject_ctx_into_fnptr_params(tokens)
    out: list[Token] = []
    i = 0
    n = len(tokens)
    while i < n:
        # Match `(*fPtr)(...)` call invocations (skip `void (*fPtr)(...)` declarations)
        if tokens[i].kind == "PUNCT" and tokens[i].text == "(":
            p = prev_sig(tokens, i - 1)
            is_decl = p >= 0 and tokens[p].kind == "IDENT" and tokens[p].text in ("void", "SpiceBoolean")
            j1 = next_sig(tokens, i + 1)
            if not is_decl and j1 < n and tokens[j1].kind == "PUNCT" and tokens[j1].text == "*":
                j2 = next_sig(tokens, j1 + 1)
                if j2 < n and tokens[j2].kind == "IDENT" and tokens[j2].text == "fPtr":
                    j3 = next_sig(tokens, j2 + 1)
                    if j3 < n and tokens[j3].kind == "PUNCT" and tokens[j3].text == ")":
                        j4 = next_sig(tokens, j3 + 1)
                        if j4 < n and tokens[j4].kind == "PUNCT" and tokens[j4].text == "(":
                            k = next_sig(tokens, j4 + 1)
                            out.extend(tokens[i : j4 + 1])
                            if k < n and tokens[k].kind == "PUNCT" and tokens[k].text == ")":
                                out.append(Token("IDENT", "spice_ctx__"))
                                out.append(tokens[k])
                                i = k + 1
                            else:
                                out.append(Token("IDENT", "spice_ctx__, "))
                                i = j4 + 1
                            continue
        out.append(tokens[i])
        i += 1

    out = [Token("IDENT", "\n   spice_ctx__->gf_cb_depth++;\n")] + _rewrite_returns(
        out, "spice_ctx__->gf_cb_depth--;"
    )
    return out


def rewrite_uddf_body(tokens: list[Token]) -> list[Token]:
    """Inside uddf_c body: pass `spice_ctx__` to `udfunc(...)`, guard `gf_cb_depth`,
    and short-circuit immediately if the callback signals an error."""
    out: list[Token] = []
    i = 0
    n = len(tokens)
    while i < n:
        tok = tokens[i]
        if tok.kind == "IDENT" and tok.text == "udfunc":
            j = next_sig(tokens, i + 1)
            p = prev_sig(tokens, i - 1)
            if (
                j < n
                and tokens[j].kind == "PUNCT"
                and tokens[j].text == "("
                and (p < 0 or tokens[p].text != "*")
            ):
                end = find_stmt_end(tokens, i)
                out.append(Token("IDENT", "{ spice_ctx__->gf_cb_depth++; udfunc(spice_ctx__, "))
                out.extend(tokens[j + 1 : end + 1])
                out.append(
                    Token(
                        "IDENT",
                        ' spice_ctx__->gf_cb_depth--; if ( spice_failed(spice_ctx__) ) { spice_chkout(spice_ctx__, "uddf_c"); return; } }',
                    )
                )
                i = end + 1
                continue
        out.append(tok)
        i += 1
    return out


def rewrite_special_statics(stem: str, body_tokens: list[Token]) -> list[Token]:
    """Hoist the 4 mutable wrapper statics onto SpiceContext and constify GF nw / blankStr."""
    if stem == "zzalloc":
        out: list[Token] = []
        i = 0
        n = len(body_tokens)
        while i < n:
            if body_tokens[i].kind == "IDENT" and body_tokens[i].text == "static":
                end = find_stmt_end(body_tokens, i)
                if "count" in render(body_tokens[i : end + 1]):
                    out.append(Token("IDENT", "int *spice_ac__ = &spice_ctx__->alloc_count;"))
                    i = end + 1
                    continue
            if body_tokens[i].kind == "IDENT" and body_tokens[i].text == "count":
                p = prev_sig(body_tokens, i - 1)
                if p < 0 or body_tokens[p].text not in (".", "->"):
                    out.append(Token("IDENT", "(*spice_ac__)"))
                    i += 1
                    continue
            out.append(body_tokens[i])
            i += 1
        return out

    if stem == "tkvrsn_c":
        out = []
        i = 0
        n = len(body_tokens)
        while i < n:
            if body_tokens[i].kind == "IDENT" and body_tokens[i].text == "static":
                end = find_stmt_end(body_tokens, i)
                if "verStr" in render(body_tokens[i : end + 1]):
                    out.append(Token("IDENT", "SpiceChar *verStr = spice_ctx__->tkvrsn_buf;"))
                    i = end + 1
                    continue
            out.append(body_tokens[i])
            i += 1
        return out

    if stem == "zzerror":
        out = []
        i = 0
        n = len(body_tokens)
        while i < n:
            if body_tokens[i].kind == "IDENT" and body_tokens[i].text == "static":
                end = find_stmt_end(body_tokens, i)
                if "msg_short" in render(body_tokens[i : end + 1]):
                    out.append(Token("IDENT", "char *msg_short = spice_ctx__->zzerror_buf;"))
                    i = end + 1
                    continue
            # `sizeof msg_short` -> `OUT_LEN` (since msg_short is now a pointer)
            if body_tokens[i].kind == "IDENT" and body_tokens[i].text == "sizeof":
                j = next_sig(body_tokens, i + 1)
                if j < n and body_tokens[j].kind == "IDENT" and body_tokens[j].text == "msg_short":
                    out.append(Token("IDENT", "OUT_LEN"))
                    i = j + 1
                    continue
            out.append(body_tokens[i])
            i += 1
        return out

    if stem == "zzerrorinit":
        return [
            Token(
                "IDENT",
                "\n   if ( !spice_ctx__->zzerrorinit_done ) {\n"
                '      spice_erract(spice_ctx__, "SET", (SpiceInt) sizeof("RETURN"), "RETURN");\n'
                '      spice_errdev(spice_ctx__, "SET", (SpiceInt) sizeof("NULL"), "NULL");\n'
                "      spice_ctx__->zzerrorinit_done = 1;\n"
                "   }\n",
            )
        ]

    if stem in ("gfevnt_c", "gffove_c", "gfocce_c"):
        body_str = render(body_tokens)
        body_str = re.sub(
            r"signal\s*\(\s*SIGINT\s*,\s*gfinth_c\s*\)",
            "(sctx_gf_sigint_acquire() ? SIG_ERR : SIG_DFL)",
            body_str,
        )
        body_str = re.sub(
            r"signal\s*\(\s*SIGINT\s*,\s*defSigHandler\s*\)",
            "(sctx_gf_sigint_release() ? SIG_ERR : SIG_DFL)",
            body_str,
        )
        if stem == "gfevnt_c":
            body_str = re.sub(
                r"(if\s*\(\s*defSigHandler\s*==\s*SIG_ERR\s*\)\s*\{)",
                r"\1\n            free_SpiceMemory ( work );",
                body_str,
                count=1,
            )
        body_tokens = tokenize(body_str)

    # Checked 64-bit size_t workspace allocation across all 10 GF wrappers (prevents
    # 32-bit signed overflow in `2 * nintvls`, Fortran indexing, and byte-size truncation).
    if stem in (
        "gfdist_c", "gfevnt_c", "gfilum_c", "gfpa_c", "gfposc_c",
        "gfrr_c", "gfsep_c", "gfsntc_c", "gfsubc_c", "gfuds_c",
    ):
        body_str = render(body_tokens)
        body_str = re.sub(r"\bSpiceInt(\s+nBytes\s*;)", r"size_t\1", body_str)
        body_str = re.sub(
            r"if\s*\(\s*nintvls\s*<\s*1\s*\)",
            'if ( nintvls > ((INT32_MAX / nw) - SPICE_CELL_CTRLSZ) / 2 || '
            '(size_t)((size_t)2 * (size_t)nintvls + SPICE_CELL_CTRLSZ) > SIZE_MAX / ((size_t)nw * sizeof(SpiceDouble)) ) {\n'
            '      setmsg_c ( "The specified workspace interval count # exceeds the maximum allowed workspace size." );\n'
            '      errint_c ( "#", nintvls );\n'
            '      sigerr_c ( "SPICE(VALUEOUTOFRANGE)" );\n'
            f'      chkout_c ( "{stem}" );\n'
            '      return;\n'
            '   }\n   if ( nintvls < 1 )',
            body_str,
            count=1,
        )
        body_str = re.sub(
            r"nBytes\s*=\s*\(\s*(nintvls|worksz)\s*\+\s*SPICE_CELL_CTRLSZ\s*\)\s*\*\s*nw\s*\*\s*sizeof\s*\(\s*SpiceDouble\s*\)\s*;",
            r"nBytes = (size_t)( \1 + SPICE_CELL_CTRLSZ ) * (size_t)nw * sizeof(SpiceDouble);",
            body_str,
            count=1,
        )
        body_str = re.sub(
            r'errint_c\s*\(\s*"#"\s*,\s*nBytes\s*\)',
            'errint_c ( "#", (SpiceInt)(nBytes > (size_t)INT32_MAX ? INT32_MAX : nBytes) )',
            body_str,
        )
        body_tokens = tokenize(body_str)

    # Constify read-only static tables (`nw`, `blankStr`, `diags2_c:ident`, `rotvec_c:indexs`)
    const_static_names: dict[str, str] = {}
    out = []
    i = 0
    n = len(body_tokens)
    while i < n:
        if body_tokens[i].kind == "IDENT" and body_tokens[i].text == "static":
            end = find_stmt_end(body_tokens, i)
            stmt = body_tokens[i : end + 1]
            stmt_str = render(stmt).strip()
            m_nw = re.match(r"static\s+SpiceInt\s+(nw)\s*=\s*(SPICE_GF_NW\w+)\s*;", stmt_str)
            if m_nw:
                const_static_names[m_nw.group(1)] = "SpiceInt"
                out.append(Token("IDENT", f"static const SpiceInt {m_nw.group(1)} = {m_nw.group(2)};"))
                i = end + 1
                continue
            if "blankStr" in stmt_str and "=" in stmt_str:
                out.append(Token("IDENT", 'static ConstSpiceChar * const blankStr = " ";'))
                i = end + 1
                continue
            if stem == "diags2_c" and re.match(r"static\s+SpiceDouble\s+ident\b", stmt_str):
                out.append(Token("IDENT", re.sub(r"^static\s+SpiceDouble\b", "static const SpiceDouble", stmt_str, count=1)))
                i = end + 1
                continue
            if stem == "rotvec_c" and re.match(r"static\s+SpiceInt\s+indexs\b", stmt_str):
                out.append(Token("IDENT", re.sub(r"^static\s+SpiceInt\b", "static const SpiceInt", stmt_str, count=1)))
                i = end + 1
                continue
        if body_tokens[i].kind == "PUNCT" and body_tokens[i].text == "&":
            j = next_sig(body_tokens, i + 1)
            if j < n and body_tokens[j].kind == "IDENT" and body_tokens[j].text in const_static_names:
                ctype = const_static_names[body_tokens[j].text]
                out.append(Token("IDENT", f"(({ctype} *)&{body_tokens[j].text})"))
                i = j + 1
                continue
        out.append(body_tokens[i])
        i += 1
    return out


def scalar_guard_prologue(fn_name: str) -> str:
    """Emit safety guards preventing signed overflow / nonfinite float-to-int UB."""
    if fn_name == "failed_c":
        return "\n   if ( !spice_ctx__ ) return SPICETRUE;\n"
    if fn_name == "reset_c":
        return "\n   if ( !spice_ctx__ ) return;\n"

    def err_ret(cond: str, code: str, msg: str) -> str:
        return (
            f"\n   if ( {cond} ) {{\n"
            f"      if ( spice_return(spice_ctx__) ) return;\n"
            f'      spice_chkin(spice_ctx__, "{fn_name}");\n'
            f'      spice_setmsg(spice_ctx__, "{msg}");\n'
            f'      spice_sigerr(spice_ctx__, "{code}");\n'
            f'      spice_chkout(spice_ctx__, "{fn_name}");\n'
            f"      return;\n"
            f"   }}\n"
        )

    parts: list[str] = []
    if fn_name in ("gdpool_c", "gipool_c", "gcpool_c", "gnpool_c"):
        parts.append(err_ret(
            "start == INT32_MAX",
            "SPICE(VALUEOUTOFRANGE)",
            "Start index INT32_MAX overflows 1-based Fortran indexing.",
        ))
    if fn_name in (
        "sce2s_c", "sce2c_c", "sce2t_c", "scs2e_c",
        "scencd_c", "scdecd_c", "sct2e_c", "scpart_c", "scfmt_c", "sctiks_c",
    ):
        parts.append(err_ret(
            "sc == INT32_MIN",
            "SPICE(VALUEOUTOFRANGE)",
            "Spacecraft ID INT32_MIN is not supported.",
        ))
    if fn_name in (
        "sce2s_c", "sce2c_c", "sce2t_c", "spkezp_c", "spkez_c", "spkpos_c",
        "spkezr_c", "spkgeo_c", "spkgps_c", "spkpvn_c", "pxform_c", "sxform_c",
    ):
        parts.append(err_ret(
            "!isfinite(et)",
            "SPICE(INVALIDVALUE)",
            "Non-finite epoch passed to SPICE routine.",
        ))
    if fn_name == "pxfrm2_c":
        parts.append(err_ret(
            "!isfinite(etfrom) || !isfinite(etto)",
            "SPICE(INVALIDVALUE)",
            "Non-finite epoch passed to SPICE routine.",
        ))
    if fn_name in ("scdecd_c", "sct2e_c"):
        parts.append(err_ret(
            "!isfinite(sclkdp)",
            "SPICE(INVALIDVALUE)",
            "Non-finite SCLK ticks passed to SPICE routine.",
        ))
    if fn_name == "scfmt_c":
        parts.append(err_ret(
            "!isfinite(ticks)",
            "SPICE(INVALIDVALUE)",
            "Non-finite SCLK ticks passed to SPICE routine.",
        ))
    if fn_name == "timout_c":
        parts.append(err_ret(
            "!isfinite(et) || fabs(et) > 1.0e14",
            "SPICE(VALUEOUTOFRANGE)",
            "Epoch passed to TIMOUT is non-finite or out of supported calendar range.",
        ))
    return "".join(parts)


def assert_zero_non_const_statics(name: str, code: str) -> None:
    """Generator-time invariant: no non-const static variable declarations may survive."""
    code_nc = re.sub(r"/\*[\s\S]*?\*/|//[^\n]*", "", code)
    for m in re.finditer(r"\bstatic\b[^;]*;", code_nc):
        stmt = m.group(0).strip()
        lhs = stmt.split("=", 1)[0]
        if "const" not in re.findall(r"\b[A-Za-z_]\w*\b", lhs):
            raise RuntimeError(f"Non-const static survived wrapper adaptation in {name}: {stmt!r}")


def transform_wrapper_file(
    src_path: Path,
    spicelib_funcs: frozenset[str],
    defined_spicelib: frozenset[str],
    public_map: dict[str, str],
    internal_map: dict[str, str],
) -> str:
    stem = src_path.stem
    if stem in CONST_WRAPPER_BODIES:
        ret_type, body = CONST_WRAPPER_BODIES[stem]
        pub = public_map[stem]
        return (
            '#include "spice_ctx.h"\n'
            "#include <float.h>\n"
            "#include <stdint.h>\n\n"
            f"SPICE_CTX_API {ret_type} {pub}(SpiceContext *spice_ctx__)\n"
            "{\n"
            "    (void)spice_ctx__;\n"
            f"    {body}\n"
            "}\n"
        )

    src = src_path.read_text(encoding="utf-8", errors="replace")
    tokens = tokenize(src)
    all_wrapper = set(public_map) | set(internal_map)

    out: list[str] = []
    i = 0
    n = len(tokens)
    depth = 0
    while i < n:
        tok = tokens[i]

        # Skip `#undef zzad..._c` or `#undef foo_c` lines (no SpiceZim macros exist)
        if tok.kind == "PREPROC":
            out.append(tok.text)
            i += 1
            continue

        if tok.kind == "PUNCT" and tok.text == "{":
            depth += 1
            out.append(tok.text)
            i += 1
            continue
        if tok.kind == "PUNCT" and tok.text == "}":
            depth -= 1
            out.append(tok.text)
            i += 1
            continue

        # File-scope `static` variables (e.g. `blankStr` in zzfcstring.c)
        if depth == 0 and tok.kind == "IDENT" and tok.text == "static":
            end = find_stmt_end(tokens, i)
            stmt_str = render(tokens[i : end + 1]).strip()
            if "blankStr" in stmt_str and "=" in stmt_str:
                out.append('static ConstSpiceChar * const blankStr = " ";')
                i = end + 1
                continue

        # Top-level function definition
        if depth == 0 and tok.kind == "IDENT" and tok.text in all_wrapper:
            j = next_sig(tokens, i + 1)
            if j < n and tokens[j].kind == "PUNCT" and tokens[j].text == "(":
                close_paren = find_matching(tokens, j, "(", ")")
                open_brace = next_sig(tokens, close_paren + 1)
                if open_brace < n and tokens[open_brace].kind == "PUNCT" and tokens[open_brace].text == "{":
                    close_brace = find_matching(tokens, open_brace, "{", "}")
                    fn_name = tok.text
                    is_public = fn_name in public_map
                    emitted_name = public_map.get(fn_name) or internal_map[fn_name]

                    # Inject `SPICE_CTX_API ` before the return type in `out` for public functions
                    if is_public:
                        insert_pos = len(out)
                        while insert_pos > 0:
                            s = out[insert_pos - 1]
                            if "\n" in s or ";" in s or "}" in s:
                                break
                            insert_pos -= 1
                        out.insert(insert_pos, "SPICE_CTX_API ")

                    param_toks = inject_ctx_into_fnptr_params(tokens[j + 1 : close_paren])
                    params_str = prepend_ctx_param(render(param_toks), "SpiceContext *spice_ctx__")

                    body_toks = tokens[open_brace + 1 : close_brace]
                    body_toks = rewrite_special_statics(stem, body_toks)
                    if fn_name in ADAPTER_FUNCS:
                        body_toks = rewrite_adapter_body(fn_name, body_toks)
                    elif fn_name == "uddf_c":
                        body_toks = rewrite_uddf_body(body_toks)

                    prologue = scalar_guard_prologue(fn_name)

                    body_code = rewrite_calls_in_tokens(
                        body_toks,
                        spicelib_funcs,
                        defined_spicelib,
                        public_map,
                        internal_map,
                        ctx_expr="spice_ctx__",
                    )

                    out.append(f"{emitted_name} ( {params_str} )")
                    out.append(render(tokens[close_paren + 1 : open_brace + 1]))
                    out.append(prologue)
                    out.append(body_code)
                    out.append("}")
                    i = close_brace + 1
                    continue

        out.append(tok.text)
        i += 1

    result = "".join(out)
    assert_zero_non_const_statics(src_path.name, result)
    return result


def rewrite_header_prototypes(
    src_text: str,
    public_map: dict[str, str],
    internal_map: dict[str, str],
    skip_decls: frozenset[str],
    emit_api_macro: bool,
) -> str:
    """Rewrite C function prototypes in a header file to add `SpiceContext *ctx`."""
    tokens = tokenize(src_text)
    all_targets = set(public_map) | set(internal_map)
    out: list[str] = []
    i = 0
    n = len(tokens)
    while i < n:
        tok = tokens[i]
        if tok.kind == "IDENT" and (tok.text in all_targets or tok.text in skip_decls):
            j = next_sig(tokens, i + 1)
            if j < n and tokens[j].kind == "PUNCT" and tokens[j].text == "(":
                close = find_matching(tokens, j, "(", ")")
                semi = next_sig(tokens, close + 1)
                if semi < n and tokens[semi].kind == "PUNCT" and tokens[semi].text == ";":
                    fn_name = tok.text
                    # Find start of this declaration in `out`
                    decl_start = len(out)
                    while decl_start > 0:
                        s = out[decl_start - 1]
                        if ";" in s or "{" in s or "}" in s or s.lstrip().startswith("#") or "*/" in s:
                            break
                        decl_start -= 1

                    if fn_name in skip_decls:
                        del out[decl_start:]
                        i = semi + 1
                        continue

                    if emit_api_macro and fn_name in public_map:
                        # Skip leading whitespace before inserting SPICE_CTX_API
                        ins = decl_start
                        while ins < len(out) and out[ins].strip() == "":
                            ins += 1
                        out.insert(ins, "SPICE_CTX_API ")

                    param_toks = inject_ctx_into_fnptr_params(tokens[j + 1 : close])
                    params_str = prepend_ctx_param(render(param_toks), "SpiceContext *ctx")
                    emitted_name = public_map.get(fn_name) or internal_map[fn_name]
                    out.append(f"{emitted_name} ( {params_str} );")
                    i = semi + 1
                    continue

        out.append(tok.text)
        i += 1
    return "".join(out)


MACRO_TOKEN_RE = re.compile(
    r"""
    (?P<COMMENT>/\*[\s\S]*?\*/|//[^\n]*)
    | (?P<STRING>"(?:\\.|[^"\\])*")
    | (?P<CHAR>'(?:\\.|[^'\\])*')
    | (?P<IDENT>[A-Za-z_][A-Za-z0-9_]*)
    | (?P<NUMBER>(?:0[xX][0-9a-fA-F]+|\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?[uUlLfF]*)
    | (?P<WS>[ \t\r\n]+)
    | (?P<PUNCT>->|\+\+|--|<<|>>|<=|>=|==|!=|&&|\|\||[+\-*/%&|^!=<>]=|.)
    """,
    re.VERBOSE,
)


def rewrite_macro_header(
    src_text: str,
    spicelib_funcs: frozenset[str],
    defined_spicelib: frozenset[str],
    public_map: dict[str, str],
    internal_map: dict[str, str],
) -> str:
    """Rewrite calls inside #define macros (SpiceZmc.h, zzalloc.h) to pass `spice_ctx__`."""
    tokens = [Token(m.lastgroup, m.group(0)) for m in MACRO_TOKEN_RE.finditer(src_text)]
    return rewrite_calls_in_tokens(
        tokens,
        spicelib_funcs,
        defined_spicelib,
        public_map,
        internal_map,
        ctx_expr="spice_ctx__",
        rewrite_fnptr_refs=False,
    )


def emit_headers(
    pub_inc: Path,
    priv_inc: Path,
    cspice_inc: Path,
    spicelib_funcs: frozenset[str],
    defined_spicelib: frozenset[str],
    public_map: dict[str, str],
    internal_map: dict[str, str],
) -> None:
    pub_inc.mkdir(parents=True, exist_ok=True)
    priv_inc.mkdir(parents=True, exist_ok=True)

    # 1. Public NAIF type/struct/constant headers -> pub_inc
    for hname in PUBLIC_CSPICE_TYPE_HEADERS:
        if hname == "SpiceZpl.h":
            (pub_inc / "SpiceZpl.h").write_text(
                """#ifndef HAVE_PLATFORM_MACROS_H
#define HAVE_PLATFORM_MACROS_H

#if defined(__APPLE__) && defined(__aarch64__)
#  define CSPICE_MAC_OSX_M1_64BIT_CLANG
#elif defined(__APPLE__)
#  define CSPICE_MAC_OSX_INTEL_64BIT_GCC
#elif defined(_WIN64)
#  define CSPICE_PC_64BIT_MS
#elif defined(_WIN32)
#  define CSPICE_PC_MS
#else
#  define CSPICE_PC_LINUX_64BIT_GCC
#endif

#endif /* HAVE_PLATFORM_MACROS_H */
""",
                encoding="utf-8",
            )
        elif hname == "SpiceCel.h":
            cel_txt = (cspice_inc / hname).read_text(encoding="utf-8", errors="replace")
            cel_txt = cel_txt.replace(
                "#define HAVE_SPICE_CELLS_H",
                "#define HAVE_SPICE_CELLS_H\n\n#include <string.h>",
                1,
            )
            cel_txt = re.sub(r"\bNULLCHAR\b", r"'\\0'", cel_txt)
            cel_txt = cel_txt.replace("brckti_c (", "spice_brckti ( (SpiceContext *)0,")
            cel_txt = cel_txt.replace("brckti_c(", "spice_brckti((SpiceContext *)0,")
            (pub_inc / hname).write_text(cel_txt, encoding="utf-8")
        else:
            (pub_inc / hname).write_bytes((cspice_inc / hname).read_bytes())

    # 2. Public generated API prototypes header: spice_ctx_api.h (from SpiceZpr.h)
    zpr_text = (cspice_inc / "SpiceZpr.h").read_text(encoding="utf-8", errors="replace")
    api_decls = rewrite_header_prototypes(
        zpr_text,
        public_map=public_map,
        internal_map={},
        skip_decls=SKIP_ZPR_DECLS,
        emit_api_macro=True,
    )
    # Avoid include-guard collision with stock NAIF SpiceUsr.h / SpiceZpr.h
    api_decls = api_decls.replace("HAVE_SPICEWRAPPERS_H", "SPICE_CTX_API_PROTOTYPES_H")
    (pub_inc / "spice_ctx_api.h").write_text(
        "#ifndef SPICE_CTX_API_H\n"
        "#define SPICE_CTX_API_H\n\n"
        "/* Auto-generated explicit-context prototypes for all CSPICE routines.\n"
        " * Do not include directly — include \"spice_ctx.h\". */\n\n"
        + api_decls
        + "\n#endif /* SPICE_CTX_API_H */\n",
        encoding="utf-8",
    )

    # 3. Private headers for compiling adapted wrappers & runtime/gf_sync.c -> priv_inc
    (priv_inc / "f2c.h").write_text(
        '#ifndef F2C_INCLUDE\n#define F2C_INCLUDE\n#include "f2c_rt.h"\n#endif\n',
        encoding="utf-8",
    )
    (priv_inc / "f2cMang.h").write_text("/* Handled via sctx_* namespacing. */\n", encoding="utf-8")
    (priv_inc / "SpiceZrnm.h").write_text("/* Handled via sctx_* namespacing. */\n", encoding="utf-8")
    (priv_inc / "SpiceZim.h").write_text("/* Obsolete cast macros omitted. */\n", encoding="utf-8")

    (priv_inc / "SpiceZfc.h").write_text(
        """#ifndef HAVE_SPICE_ZFC_H
#define HAVE_SPICE_ZFC_H

#ifndef HAVE_SPICE_USR_H
#  include "SpiceUsr.h"
#endif

#include "spice_ctx_internal.h"
#include "spice_spicelib_decls.h"

#endif /* HAVE_SPICE_ZFC_H */
""",
        encoding="utf-8",
    )

    # Private SpiceUsr.h forwarding to spice_ctx.h + internal context & sctx_zz* prototypes
    (priv_inc / "SpiceUsr.h").write_text(
        """#ifndef HAVE_SPICE_USER
#define HAVE_SPICE_USER

#include <math.h>
#include <stdint.h>

#include "spice_ctx.h"
#include "spice_ctx_internal.h"

#ifdef __cplusplus
extern "C" {
#endif

void         sctx_zzsynccl_c ( SpiceContext *ctx, SpiceTransDir dir, SpiceCell *cell );
void         sctx_zzgetcml_c ( SpiceContext *ctx, SpiceInt *argc, SpiceChar ***argv, SpiceBoolean init );
SpiceBoolean sctx_zzgfgeth_c ( SpiceContext *ctx );
void         sctx_zzgfsavh_c ( SpiceContext *ctx, SpiceBoolean status );

#ifdef __cplusplus
}
#endif

#endif /* HAVE_SPICE_USER */
""",
        encoding="utf-8",
    )

    # Private rewritten SpiceZmc.h
    zmc_text = (cspice_inc / "SpiceZmc.h").read_text(encoding="utf-8", errors="replace")
    (priv_inc / "SpiceZmc.h").write_text(
        rewrite_macro_header(zmc_text, spicelib_funcs, defined_spicelib, public_map, internal_map),
        encoding="utf-8",
    )

    # Private rewritten SpiceZst.h, SpiceZad.h, zzalloc.h, zzerror.h
    for hname in ("SpiceZst.h", "SpiceZad.h", "zzalloc.h", "zzerror.h"):
        raw = (cspice_inc / hname).read_text(encoding="utf-8", errors="replace")
        if hname == "zzalloc.h":
            marker = "#define ALLOC_CHECK"
            idx = raw.index(marker)
            top = rewrite_header_prototypes(
                raw[:idx],
                public_map={},
                internal_map=internal_map,
                skip_decls=frozenset(),
                emit_api_macro=False,
            )
            bot = rewrite_macro_header(
                raw[idx:], spicelib_funcs, defined_spicelib, public_map, internal_map
            )
            patched = top + bot
        else:
            patched = rewrite_header_prototypes(
                raw,
                public_map={},
                internal_map=internal_map,
                skip_decls=frozenset(),
                emit_api_macro=False,
            )
        if hname == "SpiceZad.h":
            # Ensure SpiceContext is visible in SpiceZad.h
            patched = '#include "spice_ctx.h"\n' + patched
        (priv_inc / hname).write_text(patched, encoding="utf-8")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--cspice-src", type=Path, required=True, help="Upstream cspice/src/cspice dir")
    ap.add_argument("--f2c-a-dir", type=Path, required=True, help="f2c -a -A SPICELIB .c dir")
    ap.add_argument("--output-dir", type=Path, required=True, help="Output dir for adapted wrappers & headers")
    args = ap.parse_args()

    spicelib_c = sorted(args.f2c_a_dir.glob("*.c"))
    defined_spicelib = frozenset(collect_defined_functions(spicelib_c))
    spicelib_funcs = frozenset(defined_spicelib | STATEFUL_F2C_IO | OS_EXTERNS)

    wrappers = [p for p in sorted(args.cspice_src.glob("*.c")) if is_handwritten_wrapper(p)]
    hw_defs = collect_wrapper_defs(wrappers)

    cspice_inc = args.cspice_src.parents[1] / "include"
    public_map = collect_public_api_map(cspice_inc / "SpiceZpr.h", hw_defs)
    internal_funcs = frozenset((hw_defs - set(public_map)) | RUNTIME_INTERNAL_FUNCS)
    internal_map = {fn: f"sctx_{fn}" for fn in sorted(internal_funcs)}

    src_out = args.output_dir / "src"
    pub_inc = args.output_dir / "public_include"
    priv_inc = args.output_dir / "private_include"
    src_out.mkdir(parents=True, exist_ok=True)

    emit_headers(pub_inc, priv_inc, cspice_inc, spicelib_funcs, defined_spicelib, public_map, internal_map)

    expected_names = {wp.name for wp in wrappers}
    for stale in src_out.glob("*.c"):
        if stale.name not in expected_names:
            stale.unlink()

    for wp in wrappers:
        code = transform_wrapper_file(wp, spicelib_funcs, defined_spicelib, public_map, internal_map)
        (src_out / wp.name).write_text(code, encoding="utf-8")

    (args.output_dir / "wrapper_sources.txt").write_text(
        "\n".join((src_out / wp.name).as_posix() for wp in wrappers) + "\n",
        encoding="utf-8",
    )
    print(
        f"Adapted {len(wrappers)} CSPICE wrapper files: "
        f"{len(public_map)} public spice_* functions, {len(internal_map)} sctx_-prefixed internal helpers."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
