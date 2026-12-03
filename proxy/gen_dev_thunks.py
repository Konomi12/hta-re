#!/usr/bin/env python3
"""Thunks for a COM (__stdcall) vtable: this is the first stack arg.
thunk i: pushad/pushfd; push &args(esp+40, args[0]=this); push i; call _dev_log_call; add esp,8; popfd/popad; jmp [_dev_orig_vtbl+4i]
"""
import sys
count = int(sys.argv[1])
out = [".intel_syntax noprefix", ".text"]
for i in range(count):
    out += [f"_dev_thunk_{i}:", "    pushad", "    pushfd", "    lea eax, [esp+40]", "    push eax",
            f"    push {i}", "    call _dev_log_call", "    add esp, 8", "    popfd", "    popad",
            f"    jmp dword ptr [_dev_orig_vtbl + {4 * i}]"]
out += [".data", ".globl _dev_thunks", "_dev_thunks:"] + [f"    .long _dev_thunk_{i}" for i in range(count)]
print("\n".join(out))
