#!/usr/bin/env python3
"""Patch BakaSU / KernelSU (main branch) to support SELinux `allowxperm ... nlmsg` (AVTAB_XPERMS_NLMSG) on Linux 6.16+/6.18.

Usage:
    python3 patch_bakasu_nlmsg.py <path-to-bakasu-or-kernelsu-dir>
    # Example: python3 patch_bakasu_nlmsg.py KernelSU
    # Example: python3 patch_bakasu_nlmsg.py drivers/kernelsu
"""

from pathlib import Path
import re
import sys


def resolve_selinux_dir(root: Path) -> Path:
    candidates = [
        root / "kernel" / "selinux",
        root / "selinux",
        root,
    ]
    for c in candidates:
        if (c / "sepolicy.c").is_file() and (c / "rules.c").is_file() and (c / "sepolicy.h").is_file():
            return c
    raise FileNotFoundError(
        f"Could not find sepolicy.h, sepolicy.c, and rules.c under {root}"
    )


def patch_sepolicy_h(path: Path) -> bool:
    text = path.read_text(encoding="utf-8")
    if "ksu_allowxperm_op(" in text:
        print(f"[skip] {path} already patched")
        return False

    m = re.search(
        r"(bool\s+ksu_dontauditxperm\s*\([^;]*\);\s*)",
        text,
        flags=re.MULTILINE,
    )
    if not m:
        raise RuntimeError(f"Could not locate ksu_dontauditxperm declaration in {path}")

    addition = (
        "\n"
        "bool ksu_allowxperm_op(struct policydb *db, const char *src, const char *tgt,\n"
        "\t\t       const char *cls, const char *op, const char *range);\n"
        "bool ksu_auditallowxperm_op(struct policydb *db, const char *src, const char *tgt,\n"
        "\t\t\t    const char *cls, const char *op, const char *range);\n"
        "bool ksu_dontauditxperm_op(struct policydb *db, const char *src, const char *tgt,\n"
        "\t\t\t   const char *cls, const char *op, const char *range);\n"
    )
    new_text = text[: m.end()] + addition + text[m.end() :]
    path.write_text(new_text, encoding="utf-8")
    print(f"[ok] patched {path}")
    return True


def patch_sepolicy_c(path: Path) -> bool:
    text = path.read_text(encoding="utf-8")
    if "AVTAB_XPERMS_NLMSG" in text and "ksu_allowxperm_op(" in text:
        print(f"[skip] {path} already patched")
        return False

    # 1. Forward declaration of add_xperm_rule_raw
    decl_raw_pat = re.compile(
        r"static\s+void\s+add_xperm_rule_raw\s*\(\s*struct\s+policydb\s*\*db\s*,\s*"
        r"struct\s+type_datum\s*\*src\s*,\s*struct\s+type_datum\s*\*tgt\s*,\s*"
        r"struct\s+class_datum\s*\*cls\s*,\s*uint16_t\s+low\s*,\s*uint16_t\s+high\s*,\s*"
        r"int\s+effect\s*,\s*bool\s+invert\s*\)\s*;",
        flags=re.MULTILINE,
    )
    if decl_raw_pat.search(text):
        text = decl_raw_pat.sub(
            "static void add_xperm_rule_raw(struct policydb *db, struct type_datum *src,\n"
            "\t\t\t       struct type_datum *tgt, struct class_datum *cls,\n"
            "\t\t\t       uint16_t low, uint16_t high, int effect,\n"
            "\t\t\t       bool invert, bool is_nlmsg);",
            text,
            count=1,
        )

    # 2. Forward declaration of add_xperm_rule
    decl_rule_pat = re.compile(
        r"static\s+bool\s+add_xperm_rule\s*\(\s*struct\s+policydb\s*\*db\s*,\s*"
        r"const\s+char\s*\*s\s*,\s*const\s+char\s*\*t\s*,\s*const\s+char\s*\*c\s*,\s*"
        r"const\s+char\s*\*range\s*,\s*int\s+effect\s*,\s*bool\s+invert\s*\)\s*;",
        flags=re.MULTILINE,
    )
    if decl_rule_pat.search(text):
        text = decl_rule_pat.sub(
            "static bool add_xperm_rule(struct policydb *db, const char *s, const char *t,\n"
            "\t\t\t   const char *c, const char *op, const char *range,\n"
            "\t\t\t   int effect, bool invert);",
            text,
            count=1,
        )

    # 3. Definition of add_xperm_rule_raw
    def_raw_pat = re.compile(
        r"static\s+void\s+add_xperm_rule_raw\s*\(\s*struct\s+policydb\s*\*db\s*,\s*"
        r"struct\s+type_datum\s*\*src\s*,\s*struct\s+type_datum\s*\*tgt\s*,\s*"
        r"struct\s+class_datum\s*\*cls\s*,\s*uint16_t\s+low\s*,\s*uint16_t\s+high\s*,\s*"
        r"int\s+effect\s*,\s*bool\s+invert\s*\)",
        flags=re.MULTILINE,
    )
    m_def_raw = def_raw_pat.search(text)
    if not m_def_raw:
        raise RuntimeError(f"Could not locate add_xperm_rule_raw definition in {path}")
    text = def_raw_pat.sub(
        "static void add_xperm_rule_raw(struct policydb *db, struct type_datum *src,\n"
        "\t\t\t       struct type_datum *tgt, struct class_datum *cls,\n"
        "\t\t\t       uint16_t low, uint16_t high, int effect,\n"
        "\t\t\t       bool invert, bool is_nlmsg)",
        text,
        count=1,
    )

    # 4. Recursive calls inside add_xperm_rule_raw and direct call in add_xperm_rule
    text = re.sub(
        r"add_xperm_rule_raw\(([^;]+?,\s*effect\s*,\s*invert)\);",
        r"add_xperm_rule_raw(\1, is_nlmsg);",
        text,
        flags=re.DOTALL,
    )

    # 5. Inject AVTAB_XPERMS_NLMSG handling right before ioctl_driver(low) != ioctl_driver(high)
    ioctl_branch_pat = re.compile(
        r"([ \t]*)(if\s*\(\s*ioctl_driver\s*\(\s*low\s*\)\s*!=\s*ioctl_driver\s*\(\s*high\s*\)\s*\))",
        flags=re.MULTILINE,
    )
    m_ioctl = ioctl_branch_pat.search(text)
    if not m_ioctl:
        raise RuntimeError(f"Could not locate ioctl_driver(low) != ioctl_driver(high) in {path}")
    indent = m_ioctl.group(1)
    nlmsg_block = (
        "#ifdef AVTAB_XPERMS_NLMSG\n"
        f"{indent}if (is_nlmsg) {{\n"
        f"{indent}\tu8 drv_low = ioctl_driver(low);\n"
        f"{indent}\tu8 drv_high = ioctl_driver(high);\n"
        f"{indent}\tu8 drv;\n"
        f"{indent}\tfor (drv = drv_low; drv <= drv_high; ++drv) {{\n"
        f"{indent}\t\tu16 start = (drv == drv_low) ? ioctl_func(low) : 0x00;\n"
        f"{indent}\t\tu16 end = (drv == drv_high) ? ioctl_func(high) : 0xFF;\n"
        f"{indent}\t\tint i;\n"
        f"{indent}\t\tmemset(&xperms, 0, sizeof(xperms));\n"
        f"{indent}\t\txperms.specified = AVTAB_XPERMS_NLMSG;\n"
        f"{indent}\t\txperms.driver = drv;\n"
        f"{indent}\t\tfor (i = start; i <= end; ++i) {{\n"
        f"{indent}\t\t\tif (invert)\n"
        f"{indent}\t\t\t\txperm_clear(i, xperms.perms.p);\n"
        f"{indent}\t\t\telse\n"
        f"{indent}\t\t\t\txperm_set(i, xperms.perms.p);\n"
        f"{indent}\t\t}}\n"
        f"{indent}\t\tnode = get_avtab_node(db, &key, &xperms);\n"
        f"{indent}\t\tif (!node) {{\n"
        f"{indent}\t\t\tpr_warn(\"add_xperm_rule_raw(nlmsg) cannot found node!\\n\");\n"
        f"{indent}\t\t\treturn;\n"
        f"{indent}\t\t}}\n"
        f"{indent}\t\tdatum = &node->datum;\n"
        f"{indent}\t\tfor (i = 0; i < ARRAY_SIZE(xperms.perms.p); i++)\n"
        f"{indent}\t\t\tdatum->u.xperms->perms.p[i] |= xperms.perms.p[i];\n"
        f"{indent}\t\tif (drv == 0xFF)\n"
        f"{indent}\t\t\tbreak;\n"
        f"{indent}\t}}\n"
        f"{indent}\treturn;\n"
        f"{indent}}}\n"
        "#endif\n"
    )
    text = text[: m_ioctl.start()] + nlmsg_block + text[m_ioctl.start() :]

    # 6. Definition of add_xperm_rule
    def_rule_pat = re.compile(
        r"static\s+bool\s+add_xperm_rule\s*\(\s*struct\s+policydb\s*\*db\s*,\s*"
        r"const\s+char\s*\*s\s*,\s*const\s+char\s*\*t\s*,\s*const\s+char\s*\*c\s*,\s*"
        r"const\s+char\s*\*range\s*,\s*int\s+effect\s*,\s*bool\s+invert\s*\)\s*\{",
        flags=re.MULTILINE,
    )
    if not def_rule_pat.search(text):
        raise RuntimeError(f"Could not locate add_xperm_rule definition in {path}")
    text = def_rule_pat.sub(
        "static bool add_xperm_rule(struct policydb *db, const char *s, const char *t,\n"
        "\t\t\t   const char *c, const char *op, const char *range,\n"
        "\t\t\t   int effect, bool invert)\n"
        "{\n"
        "\tbool is_nlmsg = (op && strcmp(op, \"nlmsg\") == 0);",
        text,
        count=1,
    )

    # 7. Update ksu_*xperm wrappers and add ksu_*xperm_op
    wrappers_pat = re.compile(
        r"bool\s+ksu_allowxperm\s*\([^)]*\)\s*\{[^}]*\}\s*"
        r"bool\s+ksu_auditallowxperm\s*\([^)]*\)\s*\{[^}]*\}\s*"
        r"bool\s+ksu_dontauditxperm\s*\([^)]*\)\s*\{[^}]*\}",
        flags=re.MULTILINE,
    )
    if not wrappers_pat.search(text):
        raise RuntimeError(f"Could not locate ksu_*xperm wrapper block in {path}")

    new_wrappers = (
        "bool ksu_allowxperm_op(struct policydb *db, const char *src, const char *tgt,\n"
        "\t\t       const char *cls, const char *op, const char *range)\n"
        "{\n"
        "\treturn add_xperm_rule(db, src, tgt, cls, op, range, AVTAB_XPERMS_ALLOWED, false);\n"
        "}\n\n"
        "bool ksu_auditallowxperm_op(struct policydb *db, const char *src, const char *tgt,\n"
        "\t\t\t    const char *cls, const char *op, const char *range)\n"
        "{\n"
        "\treturn add_xperm_rule(db, src, tgt, cls, op, range, AVTAB_XPERMS_AUDITALLOW, false);\n"
        "}\n\n"
        "bool ksu_dontauditxperm_op(struct policydb *db, const char *src, const char *tgt,\n"
        "\t\t\t   const char *cls, const char *op, const char *range)\n"
        "{\n"
        "\treturn add_xperm_rule(db, src, tgt, cls, op, range, AVTAB_XPERMS_DONTAUDIT, false);\n"
        "}\n\n"
        "bool ksu_allowxperm(struct policydb *db, const char *src, const char *tgt,\n"
        "\t\t    const char *cls, const char *range)\n"
        "{\n"
        "\treturn ksu_allowxperm_op(db, src, tgt, cls, NULL, range);\n"
        "}\n\n"
        "bool ksu_auditallowxperm(struct policydb *db, const char *src, const char *tgt,\n"
        "\t\t\t const char *cls, const char *range)\n"
        "{\n"
        "\treturn ksu_auditallowxperm_op(db, src, tgt, cls, NULL, range);\n"
        "}\n\n"
        "bool ksu_dontauditxperm(struct policydb *db, const char *src, const char *tgt,\n"
        "\t\t\tconst char *cls, const char *range)\n"
        "{\n"
        "\treturn ksu_dontauditxperm_op(db, src, tgt, cls, NULL, range);\n"
        "}"
    )
    text = wrappers_pat.sub(new_wrappers, text, count=1)

    path.write_text(text, encoding="utf-8")
    print(f"[ok] patched {path}")
    return True


def patch_rules_c(path: Path) -> bool:
    text = path.read_text(encoding="utf-8")
    if "ksu_allowxperm_op(" in text:
        print(f"[skip] {path} already patched")
        return False

    replaced = 0
    # New batch API (args[0..4], where args[3] is operation)
    for fn in ("ksu_allowxperm", "ksu_auditallowxperm", "ksu_dontauditxperm"):
        pat_batch = re.compile(
            rf"{fn}\s*\(\s*db\s*,\s*args\[0\]\s*,\s*args\[1\]\s*,\s*args\[2\]\s*,\s*args\[4\]\s*\)"
        )
        text, n = pat_batch.subn(
            f"{fn}_op(db, args[0], args[1], args[2], args[3], args[4])", text
        )
        replaced += n

    # Legacy API fallback (sepol1..sepol5, where sepol4 is operation)
    if replaced == 0:
        for fn in ("ksu_allowxperm", "ksu_auditallowxperm", "ksu_dontauditxperm"):
            pat_legacy = re.compile(
                rf"{fn}\s*\(\s*db\s*,\s*sepol1\s*,\s*sepol2\s*,\s*sepol3\s*,\s*sepol5\s*\)"
            )
            text, n = pat_legacy.subn(
                f"{fn}_op(db, sepol1, sepol2, sepol3, sepol4, sepol5)", text
            )
            replaced += n

    if replaced == 0:
        raise RuntimeError(f"Could not locate KSU_SEPOLICY_CMD_XPERM calls in {path}")

    path.write_text(text, encoding="utf-8")
    print(f"[ok] patched {path} ({replaced} call sites)")
    return True


def main() -> int:
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} <bakasu-or-kernelsu-dir>", file=sys.stderr)
        return 2

    selinux_dir = resolve_selinux_dir(Path(sys.argv[1]))
    patch_sepolicy_h(selinux_dir / "sepolicy.h")
    patch_sepolicy_c(selinux_dir / "sepolicy.c")
    patch_rules_c(selinux_dir / "rules.c")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())