#!/usr/bin/env python3
"""Generate i686 GNU-as thunks that log a vtable call and tail-jump to the original method.

Each thunk i:
    pushad / pushfd                 ; preserve everything incl. ecx (this) and flags
    lea  eax, [esp+40]              ; caller's stack args (after ret addr: esp+36 -> +4)
    push eax ; push i ; push ecx    ; log_call(this, index, args)
    call _log_call ; add esp, 12
    popfd / popad
    jmp  [_g_orig_vtbl + 4*i]       ; original method, untouched stack -> works for any arg count
"""
import sys

name, count = sys.argv[1], int(sys.argv[2])
out = [".intel_syntax noprefix", ".text"]
for i in range(count):
    out += [
        f".globl _{name}_thunk_{i}",
        f"_{name}_thunk_{i}:",
        "    pushad",
        "    pushfd",
        "    lea eax, [esp+40]",
        "    push eax",
        f"    push {i}",
        "    push ecx",
        f"    call _{name}_log_call",
        "    add esp, 12",
        "    popfd",
        "    popad",
        f"    jmp dword ptr [_{name}_orig_vtbl + {4 * i}]",
    ]
out += [".data", f".globl _{name}_thunks", f"_{name}_thunks:"]
out += [f"    .long _{name}_thunk_{i}" for i in range(count)]
print("\n".join(out))
