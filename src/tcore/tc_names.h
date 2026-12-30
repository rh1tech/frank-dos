/* tcore: names of murm386 that another file here has, too */
#pragma once
#define fpu_new         tc_fpu_new
#define fpu_delete      tc_fpu_delete
#define fpu_exec1       tc_fpu_exec1
#define fpu_exec2       tc_fpu_exec2
#define cpu_load8       tc_cpu_load8
#define cpu_load16      tc_cpu_load16
#define cpu_load32      tc_cpu_load32
#define cpu_store8      tc_cpu_store8
#define cpu_store16     tc_cpu_store16
#define cpu_store32     tc_cpu_store32
#define cpu_setexc      tc_cpu_setexc
void tc_cpu_setexc(void *cpu, int exception, uint32_t error);
