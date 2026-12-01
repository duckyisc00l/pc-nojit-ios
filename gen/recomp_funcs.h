#pragma once
#include "cpu64.h"

/* 21 recompiled functions */

void L_000140001000(CPU *c);  /* 0x140001000 op_add */
void L_000140001010(CPU *c);  /* 0x140001010 op_mul */
void L_000140001020(CPU *c);  /* 0x140001020 op_xor */
void L_000140001030(CPU *c);  /* 0x140001030 op_sub */
void L_000140001040(CPU *c);  /* 0x140001040 a_get */
void L_000140001050(CPU *c);  /* 0x140001050 a_scale */
void L_000140001060(CPU *c);  /* 0x140001060 b_get */
void L_000140001070(CPU *c);  /* 0x140001070 b_scale */
void L_000140001080(CPU *c);  /* 0x140001080 cb_body */
void L_0001400010B0(CPU *c);  /* 0x1400010b0 fib */
void L_0001400010F0(CPU *c);  /* 0x1400010f0 fold_ps */
void L_000140001110(CPU *c);  /* 0x140001110 mix */
void L_000140001150(CPU *c);  /* 0x140001150 t_bits */
void L_0001400011C0(CPU *c);  /* 0x1400011c0 t_indirect */
void L_000140001280(CPU *c);  /* 0x140001280 t_int */
void L_0001400013A0(CPU *c);  /* 0x1400013a0 t_mem */
void L_0001400015F0(CPU *c);  /* 0x1400015f0 t_packed */
void L_0001400018B0(CPU *c);  /* 0x1400018b0 t_scalar */
void L_000140001990(CPU *c);  /* 0x140001990 t_switch */
void L_000140001A74(CPU *c);  /* 0x140001a74 sub_140001A74_split */
void L_000140001A80(CPU *c);  /* 0x140001a80 x2_entry */
