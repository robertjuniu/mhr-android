#!/usr/bin/env python3
# stand-in for flex, ir3_lexer.l only (see the bison stand-in): an empty lexer
import sys
a = sys.argv[1:]
if "--version" in a or not a: print("flex 2.6.4 (stub)"); sys.exit(0)
open(a[a.index("-o") + 1], "w").write("/* ir3 lexer: not built (stub flex) */\n")
