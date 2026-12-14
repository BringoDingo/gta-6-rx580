# isa_categories.py <ours.isa.txt> <original.s>: counts the instructions of a driver disassembly (gfx_stats GFX_DIS=1)
# and of the title's own RDNA2 listing by kind (vector int/bit, cndmask, compare, mov, scalar mask/exec, memory...), to show
# where a translated shader spends its extra instructions.
import re,sys,collections
def cat(op,rest):
    if op.startswith(('image_','buffer_load','buffer_store','tbuffer')): return 'mem:image/buffer'
    if op.startswith(('flat_','global_','scratch_')): return 'mem:flat/global'
    if op.startswith('s_load') or op.startswith('s_buffer_load'): return 'mem:scalar-load'
    if op.startswith('ds_'): return 'mem:lds'
    if op.startswith('exp'): return 'export'
    if op.startswith('s_waitcnt') or op.startswith('s_nop') or op.startswith('s_inst') : return 'wait/nop'
    if op.startswith(('s_branch','s_cbranch','s_endpgm','s_setpc','s_getpc','s_swappc')): return 'branch'
    if op in('s_and_b64','s_or_b64','s_andn2_b64','s_xor_b64','s_mov_b64','s_and_saveexec_b64','s_or_saveexec_b64','s_andn2_saveexec_b64','s_and_b32','s_or_b32','s_andn2_b32','s_wqm_b64','s_not_b64','s_cselect_b64','s_orn2_b64','s_nand_b64','s_nor_b64') or 'exec' in rest: return 'sALU:mask/exec(64bit)'
    if op.startswith('s_'): return 'sALU:other'
    if op.startswith('v_readfirstlane') or op.startswith('v_readlane') or op.startswith('v_writelane'): return 'vALU:lane'
    if op.startswith('v_cmp'): return 'vALU:compare'
    if op.startswith('v_cndmask'): return 'vALU:cndmask'
    if op.startswith(('v_mov','v_cvt_f32_u32','v_cvt_f32_i32')) and op=='v_mov_b32': return 'vALU:mov'
    if re.search(r'f16|_f32|mad_f32|fma_f32|mul_f32|add_f32|sub|rcp|rsq|sqrt|exp_f32|log_f32|sin|cos|floor|fract|trunc|ceil|max_f32|min_f32|med3_f32|interp|cvt_f32|cvt_pk',op) and not re.search(r'u32|i32|b32',op.replace('f32','')): return 'vALU:float'
    if re.search(r'_[ui](32|64)|_b(32|64)|bfe|bfi|bcnt|mbcnt|lshl|lshr|ashr|addc|subb|mul_lo|mul_hi|mad_u|mad_i',op): return 'vALU:int/bit'
    return 'vALU:other-float'
def run(f):
    c=collections.Counter(); n=0
    for l in open(f,errors='replace'):
        m=re.match(r'^\s+([a-z][a-z0-9_]*)\s*(.*?)\s*(?://|;).*$',l) or re.match(r'^\s+([a-z][a-z0-9_]*)\s*(.*)$',l)
        if not m: continue
        op,rest=m[1],m[2]
        if not re.match(r'^(v_|s_|buffer_|tbuffer_|image_|ds_|flat_|global_|scratch_|exp)',op): continue
        c[cat(op,rest)]+=1; n+=1
    return n,c
a=run(sys.argv[1]); b=run(sys.argv[2])
print(f"{'category':26} {'ours':>7} {'orig':>7} {'extra':>7}")
keys=sorted(set(a[1])|set(b[1]),key=lambda k:-(a[1][k]-b[1][k]))
for k in keys: print(f"{k:26} {a[1][k]:7} {b[1][k]:7} {a[1][k]-b[1][k]:7}")
print(f"{'TOTAL':26} {a[0]:7} {b[0]:7} {a[0]-b[0]:7}")
