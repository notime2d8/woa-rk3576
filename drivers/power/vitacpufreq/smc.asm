; SPDX-License-Identifier: BSD-2-Clause-Patent
;
; ULONG64 VitaCfSmc(ULONG64 FunctionId, ULONG64 Arg1, ULONG64 Arg2, ULONG64 Arg3)
;
; One SMC #0 into TF-A. Arguments arrive in x0-x3 and the result returns in
; x0, as SMCCC expects. SMCCC lets the secure side change x0-x17, which the
; Windows ARM64 calling convention already treats as caller-saved scratch,
; so nothing else needs saving.

        AREA    |.text|, CODE, READONLY, ALIGN=4

        EXPORT  VitaCfSmc
VitaCfSmc PROC
        smc     #0
        ret
        ENDP

        END
