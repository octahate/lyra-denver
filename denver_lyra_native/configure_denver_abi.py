"""Select little endian in the isolated Denver GNU toolchain build."""
from pathlib import Path
import sys

sources = Path(sys.argv[1])
binutils = sources / "binutils-2.44"
gcc = sources / "gcc-14.3.0"

# Keep the stock target name inside this private toolchain. GAS, BFD, and GCC
# must agree about data, code, and relocation byte order.
edits = {
    binutils / "bfd/elf32-or1k.c": (
        ("#define TARGET_BIG_SYM", "#define TARGET_LITTLE_SYM"),
        ("#define TARGET_BIG_NAME", "#define TARGET_LITTLE_NAME"),
    ),
    binutils / "gas/config/tc-or1k.h": (
        ("#define TARGET_BYTES_BIG_ENDIAN 1", "#define TARGET_BYTES_BIG_ENDIAN 0"),
    ),
    binutils / "gas/config/tc-or1k.c": (
        ("CGEN_ENDIAN_BIG,", "CGEN_ENDIAN_LITTLE,"),
        ("number_to_chars_bigendian (buf, val, n);", "number_to_chars_littleendian (buf, val, n);"),
    ),
    binutils / "ld/emulparams/elf32or1k.sh": (
        ("EMBEDDED=yes\n", "EMBEDDED=yes\nGENERATE_SHLIB_SCRIPT=yes\nGENERATE_PIE_SCRIPT=yes\n"),
    ),
    gcc / "gcc/config/or1k/or1k.h": (
        ("#define BYTES_BIG_ENDIAN 1", "#define BYTES_BIG_ENDIAN 0"),
        ("#define WORDS_BIG_ENDIAN 1", "#define WORDS_BIG_ENDIAN 0"),
    ),
    # LTO emits assembly without replaying file-scope assembly from forced
    # headers. Mark the compiler output directly when scheduling is disabled.
    gcc / "gcc/config/or1k/or1k.cc": (
        (
            "#undef  TARGET_ASM_OUTPUT_MI_THUNK\n",
            """static void
or1k_denver_file_start (void)
{
  default_file_start ();
  if (!flag_delayed_branch)
    fputs ("\\t.nodelay\\n", asm_out_file);
}

#undef  TARGET_ASM_FILE_START
#define TARGET_ASM_FILE_START or1k_denver_file_start

#undef  TARGET_ASM_OUTPUT_MI_THUNK
""",
        ),
    ),
    # The standard PIC prologue uses the call delay slot and assumes r9
    # points eight bytes past the call. Denver leaves r9 at call PC + 4.
    gcc / "gcc/config/or1k/or1k.md": (
        (
            r"""return ("l.jal\t8\;"
	  " l.movhi\t%0, gotpchi(_GLOBAL_OFFSET_TABLE_-4)\;"
	  "l.ori\t%0, %0, gotpclo(_GLOBAL_OFFSET_TABLE_+0)\;"
	  "l.add\t%0, %0, r9");
}
  [(set_attr "length" "16")
   (set_attr "type" "multi")])""",
            r"""return ("l.jal\t8\;"
	  "l.nop\;"
	  "l.movhi\t%0, gotpchi(_GLOBAL_OFFSET_TABLE_+4)\;"
	  "l.ori\t%0, %0, gotpclo(_GLOBAL_OFFSET_TABLE_+8)\;"
	  "l.add\t%0, %0, r9");
}
  [(set_attr "length" "20")
   (set_attr "type" "multi")])""",
        ),
    ),
}

for path, replacements in edits.items():
    before = path.read_text()
    after = before
    for old, new in replacements:
        if after.count(new) == 1:
            continue
        if after.count(old) == 1 and new not in after:
            after = after.replace(old, new)
        else:
            raise SystemExit(f"Unexpected target definition in {path}: {old}")
    if after != before:
        path.write_text(after)
