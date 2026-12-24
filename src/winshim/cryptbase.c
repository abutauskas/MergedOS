/* SPDX-License-Identifier: BSD-2-Clause
 * cryptbase.dll: Firefox imports RtlGenRandom (SystemFunction036) from it and
 * Wine 9.0 has no such DLL. cryptbase.def forwards the export to advapi32. */
int __stdcall DllMainCRTStartup(void *inst, unsigned reason, void *res);
int __stdcall DllMainCRTStartup(void *inst, unsigned reason, void *res) { (void)inst; (void)reason; (void)res; return 1; }
