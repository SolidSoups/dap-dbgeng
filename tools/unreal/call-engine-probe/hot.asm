; HotRegs(const void* ymmPattern /*rcx*/, void* out /*rdx*/): fill every register, hit the breakpoint at HotBp, dump them.
.code
PUBLIC HotRegs, HotBp, DirtyAll
HotRegs PROC
    push rbx
    push rbp
    push rdi
    push rsi
    push r12
    push r13
    push r14
    push r15
    sub rsp, 0B8h
i = 6
    movups [rsp], xmm6
    movups [rsp+10h], xmm7
    movups [rsp+20h], xmm8
    movups [rsp+30h], xmm9
    movups [rsp+40h], xmm10
    movups [rsp+50h], xmm11
    movups [rsp+60h], xmm12
    movups [rsp+70h], xmm13
    movups [rsp+80h], xmm14
    movups [rsp+90h], xmm15
    mov [rsp+0A0h], rdx
    vmovups ymm0, ymmword ptr [rcx]
    vmovups ymm1, ymmword ptr [rcx+20h]
    vmovups ymm2, ymmword ptr [rcx+40h]
    vmovups ymm3, ymmword ptr [rcx+60h]
    vmovups ymm4, ymmword ptr [rcx+80h]
    vmovups ymm5, ymmword ptr [rcx+0A0h]
    vmovups ymm6, ymmword ptr [rcx+0C0h]
    vmovups ymm7, ymmword ptr [rcx+0E0h]
    vmovups ymm8, ymmword ptr [rcx+100h]
    vmovups ymm9, ymmword ptr [rcx+120h]
    vmovups ymm10, ymmword ptr [rcx+140h]
    vmovups ymm11, ymmword ptr [rcx+160h]
    vmovups ymm12, ymmword ptr [rcx+180h]
    vmovups ymm13, ymmword ptr [rcx+1A0h]
    vmovups ymm14, ymmword ptr [rcx+1C0h]
    vmovups ymm15, ymmword ptr [rcx+1E0h]
    mov rax, 101h
    mov rbx, 102h
    mov rcx, 103h
    mov rdx, 104h
    mov rsi, 105h
    mov rdi, 106h
    mov rbp, 107h
    mov r8, 108h
    mov r9, 109h
    mov r10, 10Ah
    mov r11, 10Bh
    mov r12, 10Ch
    mov r13, 10Dh
    mov r14, 10Eh
    mov r15, 10Fh
    stc
HotBp LABEL NEAR
    inc rax             ; the breakpoint: must run exactly once (rax = 102h after)
    push r15
    mov r15, [rsp+0A8h] ; out (one push deeper)
    mov [r15], rax
    mov [r15+8], rbx
    mov [r15+10h], rcx
    mov [r15+18h], rdx
    mov [r15+20h], rsi
    mov [r15+28h], rdi
    mov [r15+30h], rbp
    mov [r15+38h], r8
    mov [r15+40h], r9
    mov [r15+48h], r10
    mov [r15+50h], r11
    mov [r15+58h], r12
    mov [r15+60h], r13
    mov [r15+68h], r14
    setc byte ptr [r15+78h]
    mov rax, r15
    pop r15
    mov [rax+70h], r15
    vmovups ymmword ptr [rax+80h], ymm0
    vmovups ymmword ptr [rax+0A0h], ymm1
    vmovups ymmword ptr [rax+0C0h], ymm2
    vmovups ymmword ptr [rax+0E0h], ymm3
    vmovups ymmword ptr [rax+100h], ymm4
    vmovups ymmword ptr [rax+120h], ymm5
    vmovups ymmword ptr [rax+140h], ymm6
    vmovups ymmword ptr [rax+160h], ymm7
    vmovups ymmword ptr [rax+180h], ymm8
    vmovups ymmword ptr [rax+1A0h], ymm9
    vmovups ymmword ptr [rax+1C0h], ymm10
    vmovups ymmword ptr [rax+1E0h], ymm11
    vmovups ymmword ptr [rax+200h], ymm12
    vmovups ymmword ptr [rax+220h], ymm13
    vmovups ymmword ptr [rax+240h], ymm14
    vmovups ymmword ptr [rax+260h], ymm15
    vzeroupper
    movups xmm6, [rsp]
    movups xmm7, [rsp+10h]
    movups xmm8, [rsp+20h]
    movups xmm9, [rsp+30h]
    movups xmm10, [rsp+40h]
    movups xmm11, [rsp+50h]
    movups xmm12, [rsp+60h]
    movups xmm13, [rsp+70h]
    movups xmm14, [rsp+80h]
    movups xmm15, [rsp+90h]
    add rsp, 0B8h
    pop r15
    pop r14
    pop r13
    pop r12
    pop rsi
    pop rdi
    pop rbp
    pop rbx
    ret
HotRegs ENDP
DirtyAll PROC           ; trashes every register a callee may trash, upper ymm halves included
    vpxor xmm0, xmm0, xmm0
    vzeroupper
    mov rcx, -1
    mov rdx, -1
    mov r8, -1
    mov r9, -1
    mov r10, -1
    mov r11, -1
    mov rax, 7
    clc
    ret
DirtyAll ENDP
END
