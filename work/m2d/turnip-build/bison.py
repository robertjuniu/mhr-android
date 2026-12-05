#!/usr/bin/env python3
# stand-in for bison, ir3_parser.y only: the ir3 assembler parses shader-override .asm files and the debug round trip, never a normal compile.
# shortcut: ir3_parse returns NULL (no override, no round trip); upgrade to a real bison if either is needed
import sys
a = sys.argv[1:]
if "--version" in a or not a: print("bison (GNU Bison) 3.8.2 (stub)"); sys.exit(0)
out = next(x.split("=", 1)[1] for x in a if x.startswith("--output="))
hdr = next(x.split("=", 1)[1] for x in a if x.startswith("--defines="))
decl = '#include "ir3/ir3_assembler.h"\n#include "ir3/ir3_shader.h"\nstruct ir3 * ir3_parse(struct ir3_shader_variant *v, struct ir3_kernel_info *k, FILE *f);\n'
open(hdr, "w").write("#pragma once\n#include <stdio.h>\n" + decl)
open(out, "w").write('#include <stdio.h>\n' + decl + 'struct ir3 * ir3_parse(struct ir3_shader_variant *v, struct ir3_kernel_info *k, FILE *f) { (void)v; (void)k; (void)f; return NULL; }\n')
