# SPDX-FileCopyrightText: Copyright 2026 nxemu Project
# SPDX-License-Identifier: GPL-2.0-or-later
"""The operations the bench checks, as PTX (NVIDIA's documented virtual instruction set).

Each op reads %i0..%i3 and writes %o0..%o3. Their types are one letter per value:
  f float32   u 32-bit integer   s small shift-like integer   h two packed float16
  d float64   q 64-bit integer   n float32 of moderate size   c float32 near integer range
Scratch registers: %t0..%t19 (b32), %d0..%d19 (b64), %h0..%h9 (b16), %p0..%p9 (pred).
  H four packed float16 (64 bits), mostly of moderate size, for matrix products
%k0..%k3 are constants passed as kernel parameters, %row is the row number, %lane the thread in its group.
"""

OPS = []


def op(name, inputs, outputs, body, group, **options):
    OPS.append(dict(name=name, inputs=inputs, outputs=outputs, body=body, group=group, **options))


def integer():
    g = 'integer'
    for kind in ('add', 'sub', 'mul.lo', 'min', 'max'):
        op(f'{kind}_s32', 'uu', 'u', f'{kind}.s32 %o0,%i0,%i1;', g)
    for kind in ('min', 'max', 'mul.hi'):
        op(f'{kind}_u32', 'uu', 'u', f'{kind}.u32 %o0,%i0,%i1;', g)
    op('mul.hi_s32', 'uu', 'u', 'mul.hi.s32 %o0,%i0,%i1;', g)
    op('add_sat_s32', 'uu', 'u', 'add.sat.s32 %o0,%i0,%i1;', g)
    op('sub_sat_s32', 'uu', 'u', 'sub.sat.s32 %o0,%i0,%i1;', g)
    op('add_imm', 'u', 'u', 'add.s32 %o0,%i0,0x12345678;', g)
    op('add_const', 'u', 'u', 'add.s32 %o0,%i0,%k0;', g)
    op('add3', 'uuu', 'u', 'add.s32 %t0,%i0,%i1; add.s32 %o0,%t0,%i2;', g)
    op('add3_neg', 'uuu', 'u', 'sub.s32 %t0,%i0,%i1; sub.s32 %o0,%t0,%i2;', g)
    op('mul_imm', 'u', 'u', 'mul.lo.s32 %o0,%i0,1234567;', g)
    for s in 'su':
        op(f'mul.wide_{s}32', 'uu', 'q', f'mul.wide.{s}32 %o0,%i0,%i1;', g)
        op(f'mad.wide_{s}32', 'uuq', 'q', f'mad.wide.{s}32 %o0,%i0,%i1,%i2;', g)
        op(f'mad.hi_{s}32', 'uuu', 'u', f'mad.hi.{s}32 %o0,%i0,%i1,%i2;', g)
        op(f'mul24.lo_{s}32', 'uu', 'u', f'mul24.lo.{s}32 %o0,%i0,%i1;', g)
        op(f'mul.wide_{s}16', 'uu', 'u', f'cvt.u16.u32 %h0,%i0; cvt.u16.u32 %h1,%i1; mul.wide.{s}16 %o0,%h0,%h1;', g)
        op(f'sad_{s}32', 'uuu', 'u', f'sad.{s}32 %o0,%i0,%i1,%i2;', g)
        op(f'div_{s}32', 'uu', 'u', f'or.b32 %t0,%i1,1; div.{s}32 %o0,%i0,%t0;', g)
        op(f'rem_{s}32', 'uu', 'u', f'or.b32 %t0,%i1,1; rem.{s}32 %o0,%i0,%t0;', g)
        op(f'shr_{s}32', 'us', 'u', f'shr.{s}32 %o0,%i0,%i1;', g)
        op(f'shr_imm_{s}32', 'u', 'u', f'shr.{s}32 %o0,%i0,11;', g)
        op(f'shr_{s}64', 'qs', 'q', f'shr.{s}64 %o0,%i0,%i1;', g)
        op(f'bfe_{s}32', 'uss', 'u', f'bfe.{s}32 %o0,%i0,%i1,%i2;', g)
        op(f'bfe_{s}64', 'qss', 'q', f'bfe.{s}64 %o0,%i0,%i1,%i2;', g)
        op(f'bfe_imm_{s}32', 'u', 'u', f'bfe.{s}32 %o0,%i0,5,9;', g)
        op(f'bfind_{s}32', 'u', 'u', f'bfind.{s}32 %o0,%i0;', g)
        op(f'bfind_shiftamt_{s}32', 'u', 'u', f'bfind.shiftamt.{s}32 %o0,%i0;', g)
        op(f'bfind_{s}64', 'q', 'u', f'bfind.{s}64 %o0,%i0;', g)
        op(f'min_{s}64', 'qq', 'q', f'min.{s}64 %o0,%i0,%i1;', g)
        op(f'max_{s}64', 'qq', 'q', f'max.{s}64 %o0,%i0,%i1;', g)
        op(f'mul.hi_{s}64', 'qq', 'q', f'mul.hi.{s}64 %o0,%i0,%i1;', g)
        for mode in ('clamp', 'wrap'):
            op(f'szext_{mode}_{s}32', 'us', 'u', f'szext.{mode}.{s}32 %o0,%i0,%i1;', g)
    op('mad.lo_s32', 'uuu', 'u', 'mad.lo.s32 %o0,%i0,%i1,%i2;', g)
    op('mad.lo_const', 'uu', 'u', 'mad.lo.s32 %o0,%i0,%k1,%i1;', g)
    op('mad.lo_uniform_imm', 'u', 'u', 'mad.lo.s32 %t0,%k0,%k1,15360; add.s32 %o0,%i0,%t0;', g)
    op('abs_s32', 'u', 'u', 'abs.s32 %o0,%i0;', g)
    op('neg_s32', 'u', 'u', 'neg.s32 %o0,%i0;', g)
    op('carry_add', 'uuuu', 'uuu',
       'add.cc.u32 %o0,%i0,%i1; addc.cc.u32 %o1,%i2,%i3; addc.u32 %o2,0,0;', g)
    op('borrow_sub', 'uuuu', 'uuu',
       'sub.cc.u32 %o0,%i0,%i1; subc.cc.u32 %o1,%i2,%i3; subc.u32 %o2,0,0;', g)
    for kind in ('add', 'sub', 'mul.lo'):
        op(f'{kind}_s64', 'qq', 'q', f'{kind}.s64 %o0,%i0,%i1;', g)
    op('abs_s64', 'q', 'q', 'abs.s64 %o0,%i0;', g)
    op('neg_s64', 'q', 'q', 'neg.s64 %o0,%i0;', g)
    op('mad.lo_s64', 'qqq', 'q', 'mad.lo.s64 %o0,%i0,%i1,%i2;', g)
    for shift in (1, 4, 31):
        op(f'lea_{shift}', 'uu', 'u', f'shl.b32 %t0,%i0,{shift}; add.s32 %o0,%t0,%i1;', g)
        op(f'lea64_{shift}', 'qq', 'q', f'shl.b64 %d0,%i0,{shift}; add.s64 %o0,%d0,%i1;', g)
    for s, t in (('s', 's'), ('u', 'u'), ('s', 'u')):
        op(f'dp4a_{s}{t}', 'uuu', 'u', f'dp4a.{s}32.{t}32 %o0,%i0,%i1,%i2;', g)
        op(f'dp2a.lo_{s}{t}', 'uuu', 'u', f'dp2a.lo.{s}32.{t}32 %o0,%i0,%i1,%i2;', g)
        op(f'dp2a.hi_{s}{t}', 'uuu', 'u', f'dp2a.hi.{s}32.{t}32 %o0,%i0,%i1,%i2;', g)
    for s in ('s32', 'u32'):
        op(f'vabsdiff4_{s}', 'uuu', 'u', f'vabsdiff4.{s}.{s}.{s} %o0,%i0,%i1,%i2;', g)


def logic():
    g = 'logic and bits'
    for kind in ('and', 'or', 'xor'):
        op(f'{kind}_b32', 'uu', 'u', f'{kind}.b32 %o0,%i0,%i1;', g)
    op('not_b32', 'u', 'u', 'not.b32 %o0,%i0;', g)
    op('cnot_b32', 'u', 'u', 'cnot.b32 %o0,%i0;', g)
    for table in (0x1b, 0x80, 0x96, 0xca, 0xe8, 0x35):
        op(f'lop3_{table:02x}', 'uuu', 'u', f'lop3.b32 %o0,%i0,%i1,%i2,{table:#x};', g)
    op('lop3_imm', 'uu', 'u', 'lop3.b32 %o0,%i0,0x0ff0aa55,%i1,0xca;', g)
    op('lop3_const', 'uu', 'u', 'lop3.b32 %o0,%i0,%k0,%i1,0xe4;', g)
    op('xor_b64', 'qq', 'q', 'xor.b64 %o0,%i0,%i1;', g)
    op('shl_b32', 'us', 'u', 'shl.b32 %o0,%i0,%i1;', g)
    op('shl_b64', 'qs', 'q', 'shl.b64 %o0,%i0,%i1;', g)
    for way in 'lr':
        for mode in ('clamp', 'wrap'):
            op(f'shf.{way}.{mode}', 'uus', 'u', f'shf.{way}.{mode}.b32 %o0,%i0,%i1,%i2;', g)
    op('rotate_imm', 'u', 'u', 'shf.l.wrap.b32 %o0,%i0,%i0,13;', g)
    op('popc_b32', 'u', 'u', 'popc.b32 %o0,%i0;', g)
    op('popc_b64', 'q', 'u', 'popc.b64 %o0,%i0;', g)
    op('clz_b32', 'u', 'u', 'clz.b32 %o0,%i0;', g)
    op('clz_b64', 'q', 'u', 'clz.b64 %o0,%i0;', g)
    op('brev_b32', 'u', 'u', 'brev.b32 %o0,%i0;', g)
    op('brev_b64', 'q', 'q', 'brev.b64 %o0,%i0;', g)
    op('bfi_b32', 'uuss', 'u', 'bfi.b32 %o0,%i0,%i1,%i2,%i3;', g)
    op('bfi_imm', 'uu', 'u', 'bfi.b32 %o0,%i0,%i1,7,10;', g)
    for mode in ('clamp', 'wrap'):
        op(f'bmsk_{mode}', 'ss', 'u', f'bmsk.{mode}.b32 %o0,%i0,%i1;', g)
    op('prmt', 'uuu', 'u', 'prmt.b32 %o0,%i0,%i1,%i2;', g)
    op('prmt_imm', 'uu', 'u', 'prmt.b32 %o0,%i0,%i1,0x25c1;', g)
    for mode in ('f4e', 'b4e', 'rc8', 'ecl', 'ecr', 'rc16'):
        op(f'prmt_{mode}', 'uuu', 'u', f'prmt.b32.{mode} %o0,%i0,%i1,%i2;', g)
    op('fns', 'uss', 'u', 'and.b32 %t0,%i1,31; and.b32 %t1,%i2,7; fns.b32 %o0,%i0,%t0,%t1;', g)


def compares():
    g = 'compare and select'
    for s in ('s32', 'u32'):
        for cc in ('lt', 'le', 'gt', 'ge', 'eq', 'ne'):
            op(f'setp.{cc}.{s}', 'uu', 'u', f'setp.{cc}.{s} %p0,%i0,%i1; selp.b32 %o0,111,222,%p0;', g)
    for s in ('s64', 'u64'):
        for cc in ('lt', 'ge', 'eq'):
            op(f'setp.{cc}.{s}', 'qq', 'u', f'setp.{cc}.{s} %p0,%i0,%i1; selp.b32 %o0,111,222,%p0;', g)
    float_compares = ('eq', 'ne', 'lt', 'le', 'gt', 'ge', 'equ', 'neu', 'ltu', 'leu', 'gtu', 'geu', 'num', 'nan')
    for cc in float_compares:
        op(f'setp.{cc}.f32', 'ff', 'u', f'setp.{cc}.f32 %p0,%i0,%i1; selp.b32 %o0,111,222,%p0;', g)
    for cc in ('eq', 'lt', 'geu', 'nan'):
        op(f'setp.{cc}.ftz.f32', 'ff', 'u', f'setp.{cc}.ftz.f32 %p0,%i0,%i1; selp.b32 %o0,111,222,%p0;', g)
        op(f'setp.{cc}.f64', 'dd', 'u', f'setp.{cc}.f64 %p0,%i0,%i1; selp.b32 %o0,111,222,%p0;', g)
    for join in ('and', 'or', 'xor'):
        op(f'setp.lt.{join}', 'uuuu', 'uu',
           f'setp.gt.s32 %p2,%i2,%i3; setp.lt.{join}.s32 %p0|%p1,%i0,%i1,%p2;'
           'selp.b32 %o0,1,2,%p0; selp.b32 %o1,3,4,%p1;', g)
        op(f'setp.f32.{join}', 'ffff', 'u',
           f'setp.gtu.f32 %p2,%i2,%i3; setp.le.{join}.f32 %p0,%i0,%i1,%p2; selp.b32 %o0,1,2,%p0;', g)
    op('set_bf', 'ff', 'f', 'set.lt.f32.f32 %o0,%i0,%i1;', g)
    op('set_u32', 'ff', 'u', 'set.ge.u32.f32 %o0,%i0,%i1;', g)
    op('selp_b64', 'qqu', 'q', 'setp.gt.s32 %p0,%i2,5; selp.b64 %o0,%i0,%i1,%p0;', g)
    op('slct_s32', 'uuu', 'u', 'slct.u32.s32 %o0,%i0,%i1,%i2;', g)
    op('slct_f32', 'uuf', 'u', 'slct.u32.f32 %o0,%i0,%i1,%i2;', g)
    op('pred_logic', 'uuuu', 'u',
       'setp.lt.s32 %p0,%i0,%i1; setp.lt.u32 %p1,%i1,%i2; setp.eq.s32 %p2,%i2,%i3; and.pred %p3,%p0,%p1;'
       'xor.pred %p4,%p3,%p2; not.pred %p5,%p1; or.pred %p6,%p4,%p5; selp.b32 %o0,7,9,%p6;', g)
    for kind in ('finite', 'infinite', 'number', 'notanumber', 'normal', 'subnormal'):
        op(f'testp.{kind}', 'f', 'u', f'testp.{kind}.f32 %p0,%i0; selp.b32 %o0,1,0,%p0;', g)


def float32():
    g = 'float32'
    for kind in ('add', 'sub', 'mul'):
        op(f'{kind}_f32', 'ff', 'f', f'{kind}.f32 %o0,%i0,%i1;', g)
        op(f'{kind}_ftz_f32', 'ff', 'f', f'{kind}.ftz.f32 %o0,%i0,%i1;', g)
        op(f'{kind}_sat_f32', 'ff', 'f', f'{kind}.sat.f32 %o0,%i0,%i1;', g)
        for mode in ('rz', 'rm', 'rp'):
            op(f'{kind}.{mode}_f32', 'ff', 'f', f'{kind}.{mode}.f32 %o0,%i0,%i1;', g)
    for mode in ('rn', 'rz', 'rm', 'rp'):
        op(f'fma.{mode}_f32', 'fff', 'f', f'fma.{mode}.f32 %o0,%i0,%i1,%i2;', g)
        op(f'fma.{mode}_n_f32', 'nnn', 'f', f'fma.{mode}.f32 %o0,%i0,%i1,%i2;', g)
    op('fma_ftz_f32', 'fff', 'f', 'fma.rn.ftz.f32 %o0,%i0,%i1,%i2;', g)
    op('fma_sat_f32', 'fff', 'f', 'fma.rn.sat.f32 %o0,%i0,%i1,%i2;', g)
    op('fma_neg_f32', 'fff', 'f', 'neg.f32 %t0,%i0; neg.f32 %t1,%i2; fma.rn.f32 %o0,%t0,%i1,%t1;', g)
    op('fma_imm_f32', 'ff', 'f', 'fma.rn.f32 %o0,%i0,0f3FC00000,%i1;', g)
    op('fma_const_f32', 'ff', 'f', 'fma.rn.f32 %o0,%i0,%i1,%k2;', g)
    op('add_const_f32', 'f', 'f', 'add.f32 %o0,%i0,%k2;', g)
    op('mul_const_f32', 'f', 'f', 'mul.f32 %o0,%i0,%k3;', g)
    op('add_abs_f32', 'ff', 'f', 'abs.f32 %t0,%i0; neg.f32 %t1,%i1; add.f32 %o0,%t0,%t1;', g)
    for scale in ('40000000', '41000000', '3F000000', '3E000000'):
        op(f'mul_scale_{scale}', 'ff', 'f', f'mul.f32 %t0,%i0,%i1; mul.f32 %o0,%t0,0f{scale};', g)
    for kind in ('min', 'max'):
        op(f'{kind}_f32', 'ff', 'f', f'{kind}.f32 %o0,%i0,%i1;', g)
        op(f'{kind}_ftz_f32', 'ff', 'f', f'{kind}.ftz.f32 %o0,%i0,%i1;', g)
        op(f'{kind}_nan_f32', 'ff', 'f', f'{kind}.NaN.f32 %o0,%i0,%i1;', g)
    op('abs_f32', 'f', 'f', 'abs.f32 %o0,%i0;', g)
    op('neg_f32', 'f', 'f', 'neg.f32 %o0,%i0;', g)
    op('abs_ftz_f32', 'f', 'f', 'abs.ftz.f32 %o0,%i0;', g)
    op('copysign_f32', 'ff', 'f', 'copysign.f32 %o0,%i0,%i1;', g)
    op('mov_sat_f32', 'f', 'f', 'cvt.sat.f32.f32 %o0,%i0;', g)
    op('div_rn_f32', 'ff', 'f', 'div.rn.f32 %o0,%i0,%i1;', g)
    op('div_full_f32', 'ff', 'f', 'div.full.f32 %o0,%i0,%i1;', g)
    op('rcp_rn_f32', 'f', 'f', 'rcp.rn.f32 %o0,%i0;', g)
    op('sqrt_rn_f32', 'f', 'f', 'sqrt.rn.f32 %o0,%i0;', g)

    g = 'float32 approximations'
    for kind in ('rcp.approx', 'sqrt.approx', 'rsqrt.approx', 'sin.approx', 'cos.approx', 'lg2.approx', 'ex2.approx'):
        op(f'{kind}.ftz_f32', 'f', 'f', f'{kind}.ftz.f32 %o0,%i0;', g)
        op(f'{kind}_n_f32', 'n', 'f', f'{kind}.f32 %o0,%i0;', g)
    op('tanh.approx_f32', 'f', 'f', 'tanh.approx.f32 %o0,%i0;', g)


def conversions():
    g = 'conversions'
    for mode in ('rni', 'rzi', 'rmi', 'rpi'):
        op(f'round.{mode}_f32', 'c', 'f', f'cvt.{mode}.f32.f32 %o0,%i0;', g)
        op(f'round.{mode}_f64', 'd', 'd', f'cvt.{mode}.f64.f64 %o0,%i0;', g)
        for to in ('s32', 'u32'):
            op(f'cvt.{mode}.{to}.f32', 'c', 'u', f'cvt.{mode}.{to}.f32 %o0,%i0;', g)
            op(f'cvt.{mode}.{to}.f64', 'd', 'u', f'cvt.{mode}.{to}.f64 %o0,%i0;', g)
        for to in ('s64', 'u64'):
            op(f'cvt.{mode}.{to}.f32', 'c', 'q', f'cvt.{mode}.{to}.f32 %o0,%i0;', g)
            op(f'cvt.{mode}.{to}.f64', 'd', 'q', f'cvt.{mode}.{to}.f64 %o0,%i0;', g)
    for to in ('s32', 'u32'):
        op(f'cvt.raw.{to}.f32', 'f', 'u', f'cvt.rzi.{to}.f32 %o0,%i0;', g)
        op(f'cvt.ftz.{to}.f32', 'f', 'u', f'cvt.rpi.ftz.{to}.f32 %o0,%i0;', g)
    for to in ('s16', 'u16', 's8', 'u8'):
        op(f'cvt.rzi.{to}.f32', 'c', 'u', f'cvt.rzi.{to}.f32 %h0,%i0; cvt.{to[0]}32.{to} %o0,%h0;', g)
    for mode in ('rn', 'rz', 'rm', 'rp'):
        for source in ('s32', 'u32'):
            op(f'cvt.{mode}.f32.{source}', 'u', 'f', f'cvt.{mode}.f32.{source} %o0,%i0;', g)
        for source in ('s64', 'u64'):
            op(f'cvt.{mode}.f32.{source}', 'q', 'f', f'cvt.{mode}.f32.{source} %o0,%i0;', g)
            op(f'cvt.{mode}.f64.{source}', 'q', 'd', f'cvt.{mode}.f64.{source} %o0,%i0;', g)
        op(f'cvt.{mode}.f32.f64', 'd', 'f', f'cvt.{mode}.f32.f64 %o0,%i0;', g)
        op(f'cvt.{mode}.f16.f32', 'f', 'u', f'cvt.{mode}.f16.f32 %h0,%i0; cvt.u32.u16 %o0,%h0;', g, half=True)
    for source in ('s32', 'u32'):
        op(f'cvt.f64.{source}', 'u', 'd', f'cvt.rn.f64.{source} %o0,%i0;', g)
    for source in ('s8', 'u8', 's16', 'u16'):
        op(f'cvt.f32.{source}', 'u', 'f', f'cvt.u16.u32 %h0,%i0; cvt.rn.f32.{source} %o0,%h0;', g)
        op(f'cvt.32.{source}', 'u', 'u', f'cvt.u16.u32 %h0,%i0; cvt.{source[0]}32.{source} %o0,%h0;', g)
    op('cvt.f64.f32', 'f', 'd', 'cvt.f64.f32 %o0,%i0;', g)
    op('cvt.f64.ftz.f32', 'f', 'd', 'cvt.ftz.f64.f32 %o0,%i0;', g)
    op('cvt.f32.f16', 'h', 'f', 'cvt.u16.u32 %h0,%i0; cvt.f32.f16 %o0,%h0;', g)
    for to, source in (('s16', 's32'), ('u16', 's32'), ('s8', 's32'), ('u8', 'u32'), ('u8', 's32')):
        op(f'cvt.sat.{to}.{source}', 'u', 'u', f'cvt.sat.{to}.{source} %h0,%i0; cvt.{to[0]}32.{to} %o0,%h0;', g)
    op('cvt.sat.s32.s64', 'q', 'u', 'cvt.sat.s32.s64 %o0,%i0;', g)
    op('cvt.s64.s32', 'u', 'q', 'cvt.s64.s32 %o0,%i0;', g)


def float64():
    g = 'float64'
    for kind in ('add', 'sub', 'mul'):
        op(f'{kind}_f64', 'dd', 'd', f'{kind}.f64 %o0,%i0,%i1;', g)
        op(f'{kind}.rz_f64', 'dd', 'd', f'{kind}.rz.f64 %o0,%i0,%i1;', g)
    for mode in ('rn', 'rz', 'rm', 'rp'):
        op(f'fma.{mode}_f64', 'ddd', 'd', f'fma.{mode}.f64 %o0,%i0,%i1,%i2;', g)
    for kind in ('min', 'max'):
        op(f'{kind}_f64', 'dd', 'd', f'{kind}.f64 %o0,%i0,%i1;', g)
    op('abs_f64', 'd', 'd', 'abs.f64 %o0,%i0;', g)
    op('neg_f64', 'd', 'd', 'neg.f64 %o0,%i0;', g)
    op('div_f64', 'dd', 'd', 'div.rn.f64 %o0,%i0,%i1;', g)
    op('sqrt_f64', 'd', 'd', 'sqrt.rn.f64 %o0,%i0;', g)
    op('rcp_approx_f64', 'd', 'd', 'rcp.approx.ftz.f64 %o0,%i0;', g)
    op('rsqrt_approx_f64', 'd', 'd', 'rsqrt.approx.ftz.f64 %o0,%i0;', g)


def float16():
    g = 'float16'
    def halves(count):
        return ''.join(f'mov.b32 {{%h{2 * i},%h{2 * i + 1}}},%i{i};' for i in range(count))
    out = 'cvt.u32.u16 %o0,%h9;'
    for kind in ('add', 'sub', 'mul'):
        op(f'{kind}_f16', 'hh', 'u', halves(2) + f'{kind}.rn.f16 %h9,%h0,%h3;' + out, g, half=True)
        op(f'{kind}_sat_f16', 'hh', 'u', halves(2) + f'{kind}.rn.sat.f16 %h9,%h0,%h3;' + out, g, half=True)
        op(f'{kind}_f16x2', 'hh', 'h', f'{kind}.rn.f16x2 %o0,%i0,%i1;', g)
        op(f'{kind}_ftz_f16x2', 'hh', 'h', f'{kind}.rn.ftz.f16x2 %o0,%i0,%i1;', g)
    op('fma_f16', 'hhh', 'u', halves(3) + 'fma.rn.f16 %h9,%h1,%h2,%h4;' + out, g, half=True)
    op('fma_f16x2', 'hhh', 'h', 'fma.rn.f16x2 %o0,%i0,%i1,%i2;', g)
    op('fma_sat_f16x2', 'hhh', 'h', 'fma.rn.sat.f16x2 %o0,%i0,%i1,%i2;', g)
    op('fma_relu_f16x2', 'hhh', 'h', 'fma.rn.relu.f16x2 %o0,%i0,%i1,%i2;', g)
    op('fma_relu_one_f16x2', 'hh', 'h', 'mov.b32 %t0,0x3c003c00; fma.rn.relu.f16x2 %o0,%i0,%t0,%i1;', g)
    op('fma_f16x2_swap', 'hhh', 'h',
       halves(1) + 'mov.b32 %t0,{%h1,%h0}; fma.rn.f16x2 %o0,%t0,%i1,%i2;', g)
    for kind in ('min', 'max'):
        op(f'{kind}_f16', 'hh', 'u', halves(2) + f'{kind}.f16 %h9,%h0,%h2;' + out, g, half=True)
        op(f'{kind}_f16x2', 'hh', 'h', f'{kind}.f16x2 %o0,%i0,%i1;', g)
    for cc in ('lt', 'equ'):
        op(f'setp.{cc}.f16', 'hh', 'u', halves(2) + f'setp.{cc}.f16 %p0,%h0,%h2; selp.b32 %o0,1,2,%p0;', g)
        op(f'setp.{cc}.f16x2', 'hh', 'uu',
           f'setp.{cc}.f16x2 %p0|%p1,%i0,%i1; selp.b32 %o0,1,2,%p0; selp.b32 %o1,1,2,%p1;', g)
    op('tanh_f16', 'h', 'u', halves(1) + 'tanh.approx.f16 %h9,%h0;' + out, g, half=True)
    op('ex2_f16', 'h', 'u', halves(1) + 'ex2.approx.f16 %h9,%h0;' + out, g, half=True)


def memory():
    g = 'memory'
    for t in ('u8', 's8', 'u16', 's16'):
        size = int(t[1:]) // 8
        for at in sorted({size, 4 - size}):
            op(f'ld.global.{t}+{at}', 'u', 'u', f'ld.global.{t} %o0,[%in+{at}];', g)
    op('ld.global.u64', 'q', 'q', 'ld.global.u64 %o0,[%in];', g)
    op('ld.global.v4', 'qq', 'uuuu', 'ld.global.v4.u32 {%o0,%o1,%o2,%o3},[%in];', g)
    op('st.global.u8', 'u', 'm', 'st.global.u8 [%out+1],%i0;', g)
    op('st.global.u16', 'u', 'm', 'st.global.u16 [%out+2],%i0;', g)
    op('st.global.v4', 'uuuu', 'mmmm', 'st.global.v2.u32 [%out],{%i0,%i1}; st.global.v2.u32 [%out+8],{%i2,%i3};', g)
    setup = 'st.global.u32 [%out+8],%i0;'
    for kind, t in (('add', 'u32'), ('and', 'b32'), ('or', 'b32'), ('xor', 'b32'), ('exch', 'b32'), ('min', 's32'),
                    ('max', 's32'), ('min', 'u32'), ('max', 'u32'), ('inc', 'u32'), ('dec', 'u32'), ('add', 'f32')):
        source = 'ff' if t == 'f32' else 'uu'
        op(f'atom.{kind}.{t}', source, 'um', setup + f'atom.global.{kind}.{t} %o0,[%out+8],%i1;', g)
    op('atom.cas.b32', 'uuu', 'um',
       setup + 'and.b32 %t1,%row,1; setp.eq.s32 %p0,%t1,0; selp.b32 %t0,%i0,%i1,%p0;'
       'atom.global.cas.b32 %o0,[%out+8],%t0,%i2;', g)
    setup = 'st.global.u64 [%out+8],%i0;'
    for kind, t in (('add', 'u64'), ('xor', 'b64'), ('exch', 'b64'), ('min', 's64'), ('max', 'u64')):
        op(f'atom.{kind}.{t}', 'qq', 'qm', setup + f'atom.global.{kind}.{t} %o0,[%out+8],%i1;', g)
    shared = dict(shared='.shared .align 16 .b8 room[2048];')
    address = 'and.b32 %t0,%row,127; shl.b32 %t0,%t0,4; mov.u32 %t1,room; add.u32 %t0,%t0,%t1;'
    other = 'and.b32 %t2,%row,127; xor.b32 %t2,%t2,1; shl.b32 %t2,%t2,4; mov.u32 %t1,room; add.u32 %t2,%t2,%t1;'
    op('shared_u32', 'u', 'u', address + other + 'st.shared.u32 [%t0+4],%i0; bar.sync 0; ld.shared.u32 %o0,[%t2+4];', g,
       **shared)
    op('shared_u8', 'u', 'u', address + other + 'st.shared.u32 [%t0],%i0; bar.sync 0; ld.shared.s8 %o0,[%t2+3];', g,
       **shared)
    op('shared_u64', 'q', 'q', address + other + 'st.shared.u64 [%t0+8],%i0; bar.sync 0; ld.shared.u64 %o0,[%t2+8];',
       g, **shared)
    for kind, t in (('add', 'u32'), ('max', 's32'), ('cas', 'b32')):
        extra = ',%i2' if kind == 'cas' else ''
        op(f'shared_atom.{kind}', 'uuu', 'uu', address + f'st.shared.u32 [%t0],%i0; atom.shared.{kind}.{t} %o0,[%t0],'
           f'%i1{extra}; ld.shared.u32 %o1,[%t0];', g, **shared)
    op('shared_atom_sum', 'u', 'u',
       address + 'mov.u32 %t3,room; add.u32 %t3,%t3,0; mov.u32 %t4,0; and.b32 %t5,%row,127; setp.eq.s32 %p0,%t5,0;'
       '@%p0 st.shared.u32 [%t3],%t4; bar.sync 0; atom.shared.add.u32 %t6,[%t3],%i0; bar.sync 0;'
       'ld.shared.u32 %o0,[%t3];', g, **shared)
    op('local_array', 'uuuu', 'u',
       'add.u64 %d0,%SP,0; st.local.u32 [%SP],%i0; st.local.u32 [%SP+4],%i1; st.local.u32 [%SP+8],%i2;'
       'and.b32 %t0,%i3,1; shl.b32 %t0,%t0,2; cvt.u64.u32 %d1,%t0; add.u64 %d1,%SP,%d1; ld.local.u32 %o0,[%d1+4];', g,
       local=64)


def control():
    g = 'control flow'
    op('if_else', 'uu', 'u',
       'setp.lt.s32 %p0,%i0,%i1; @%p0 bra L1; xor.b32 %t0,%i0,%i1; popc.b32 %t0,%t0; rem.u32 %o0,%i0,77; '
       'add.s32 %o0,%o0,%t0; bra L2; L1: mul.lo.s32 %t1,%i0,%i1; div.u32 %o0,%t1,13; L2:', g)
    op('loop_collatz', 'u', 'u',
       'and.b32 %t0,%i0,0xffff; or.b32 %t0,%t0,1; mov.u32 %t1,0; L1: and.b32 %t2,%t0,1; setp.eq.s32 %p0,%t2,0;'
       'shr.u32 %t3,%t0,1; mad.lo.u32 %t4,%t0,3,1; selp.b32 %t0,%t3,%t4,%p0; add.s32 %t1,%t1,1;'
       'setp.ne.s32 %p1,%t0,1; setp.lt.and.s32 %p2,%t1,400,%p1; @%p2 bra L1; mov.b32 %o0,%t1;', g)
    op('loop_break', 'uu', 'u',
       'mov.u32 %t0,0; mov.u32 %t1,%i0; L1: and.b32 %t2,%t1,15; setp.eq.s32 %p0,%t2,7; @%p0 bra L2;'
       'mad.lo.u32 %t1,%t1,1664525,1013904223; shr.u32 %t3,%t1,28; xor.b32 %t1,%t1,%t3; add.s32 %t0,%t0,1;'
       'setp.lt.s32 %p1,%t0,64; @%p1 bra L1; add.s32 %t1,%t1,%i1; L2: xor.b32 %o0,%t0,%t1;', g)
    op('switch_table', 'uu', 'u',
       'and.b32 %t0,%i0,7; T: .branchtargets $A0,$A1,$A2,$A3,$A4,$A5,$A6,$A7; brx.idx %t0,T;'
       + ''.join(f'$A{i}: {body} bra $E;' for i, body in enumerate((
           'popc.b32 %o0,%i1;', 'clz.b32 %o0,%i1;', 'brev.b32 %o0,%i1;', 'mul.hi.u32 %o0,%i1,12345;',
           'rem.u32 %o0,%i1,1001;', 'xor.b32 %o0,%i1,0x55aa;', 'div.u32 %o0,%i1,7;', 'mov.u32 %o0,99;'))) + '$E:', g)
    helper = ('.func (.reg .b32 r) helper(.reg .b32 a, .reg .b32 b)  { .reg .b32 t; mul.lo.s32 t,a,b; '
              'shr.u32 r,t,3; xor.b32 r,r,a; ret; }')
    op('function_call', 'uu', 'u',
       'call (%t0),helper,(%i0,%i1); setp.lt.s32 %p0,%t0,0; @%p0 bra L1; call (%t0),helper,(%t0,%i1); L1: mov.b32 %o0,%t0;',
       g, helper=helper)


def warp():
    g = 'warp and special registers'
    op('vote.any', 'u', 'u', 'and.b32 %t0,%i0,31; setp.eq.s32 %p0,%t0,3; vote.sync.any.pred %p1,%p0,0xffffffff; selp.b32 %o0,1,0,%p1;', g)
    op('vote.all', 'u', 'u', 'setp.ne.s32 %p0,%i0,0; vote.sync.all.pred %p1,%p0,0xffffffff; selp.b32 %o0,1,0,%p1;', g)
    op('vote.ballot', 'u', 'u', 'setp.lt.s32 %p0,%i0,0; vote.sync.ballot.b32 %o0,%p0,0xffffffff;', g)
    for mode in ('idx', 'up', 'down', 'bfly'):
        op(f'shfl.{mode}', 'us', 'uu',
           f'and.b32 %t0,%i1,31; shfl.sync.{mode}.b32 %t1|%p0,%i0,5,31,0xffffffff; mov.b32 %o0,%t1;'
           'selp.b32 %o1,1,0,%p0;', g)
    op('shfl.idx_dynamic', 'us', 'u', 'and.b32 %t0,%i1,31; shfl.sync.idx.b32 %o0,%i0,%t0,31,0xffffffff;', g)
    for kind in ('add.u32', 'min.u32', 'min.s32', 'max.u32', 'max.s32', 'and.b32', 'or.b32', 'xor.b32'):
        op(f'redux.{kind}', 'u', 'u', f'redux.sync.{kind} %o0,%i0,0xffffffff;', g)
    for kind in ('add.u32', 'min.s32', 'and.b32'):
        # Only the lanes whose input is odd take part; the others give 7
        op(f'redux.{kind}_divergent', 'u', 'u',
           f'and.b32 %t0,%i0,1; setp.eq.u32 %p0,%t0,0; @%p0 bra L1; activemask.b32 %t1; '
           f'redux.sync.{kind} %o0,%i0,%t1; bra L2; L1: mov.b32 %o0,7; L2:', g)
    op('match.any', 'u', 'u', 'and.b32 %t0,%i0,3; match.any.sync.b32 %o0,%t0,0xffffffff;', g)
    op('lane_masks', 'u', 'uuuu',
       'mov.u32 %o0,%laneid; mov.u32 %o1,%lanemask_lt; mov.u32 %o2,%lanemask_ge; mov.u32 %o3,%lanemask_eq;', g)
    op('thread_ids', 'u', 'uuuu', 'mov.u32 %o0,%tid.x; mov.u32 %o1,%ctaid.x; mov.u32 %o2,%ntid.x; mov.u32 %o3,%nctaid.x;',
       g)


def matrix():
    """Warp-wide matrix instructions. Each of the 32 threads of a warp holds its fragment of the matrices."""
    g = 'matrix'
    unpack = 'mov.b64 {%t0,%t1},%i0; mov.b64 {%t2,%t3},%i1; mov.b64 {%t4,%t5},%i2; mov.b64 {%t6,%t7},%i3;'
    op('mma.m16n8k16.f16', 'HHHH', 'H', unpack +
       'mma.sync.aligned.m16n8k16.row.col.f16.f16.f16.f16 {%t8,%t9},{%t0,%t1,%t2,%t3},{%t4,%t5},{%t6,%t7};'
       'mov.b64 %o0,{%t8,%t9};', g)
    op('mma.m16n8k16.f16.zero', 'HHH', 'H', unpack.replace('mov.b64 {%t6,%t7},%i3;', 'mov.b32 %t6,0; mov.b32 %t7,0;') +
       'mma.sync.aligned.m16n8k16.row.col.f16.f16.f16.f16 {%t8,%t9},{%t0,%t1,%t2,%t3},{%t4,%t5},{%t6,%t7};'
       'mov.b64 %o0,{%t8,%t9};', g)
    op('mma.m16n8k8.f16', 'HHH', 'H', unpack.replace(' mov.b64 {%t6,%t7},%i3;', '') +
       'mma.sync.aligned.m16n8k8.row.col.f16.f16.f16.f16 {%t8,%t9},{%t0,%t1},{%t4},{%t2,%t3};'
       'mov.b64 %o0,{%t8,%t9};', g)
    op('mma.m16n8k16.f32', 'HHHH', 'uuuu', unpack +
       'mma.sync.aligned.m16n8k16.row.col.f32.f16.f16.f32 {%o0,%o1,%o2,%o3},{%t0,%t1,%t2,%t3},{%t4,%t5},'
       '{%t6,%t7,%t3,%t1};', g)
    op('movmatrix.trans', 'u', 'u', 'movmatrix.sync.aligned.m8n8.trans.b16 %o0,%i0;', g)
    # ldmatrix: each thread stores a 16-byte row of eight b16 values in shared memory, then reads the matrices
    # whose row addresses other threads give (a permutation within the warp).
    shared = dict(shared='.shared .align 16 .b8 room[2048];')
    store = ('mov.u32 %t9,room; shl.b32 %t0,%lane,4; add.u32 %t0,%t0,%t9; st.shared.v2.b64 [%t0],{%i0,%i1}; bar.sync 0;'
             'and.b32 %t1,%lane,96; mad.lo.u32 %t2,%lane,13,7; and.b32 %t2,%t2,31; or.b32 %t1,%t1,%t2;'
             'shl.b32 %t1,%t1,4; add.u32 %t1,%t1,%t9;')
    for count, outputs in ((1, 'u'), (2, 'uu'), (4, 'uuuu')):
        registers = ','.join(f'%o{i}' for i in range(count))
        for trans in ('', '.trans'):
            op(f'ldmatrix.x{count}{trans}', 'qq', outputs,
               store + f'ldmatrix.sync.aligned.m8n8.x{count}{trans}.shared.b16 {{{registers}}},[%t1];', g, **shared)


integer()
logic()
compares()
float32()
conversions()
float64()
float16()
memory()
control()
warp()
matrix()
assert len({entry['name'] for entry in OPS}) == len(OPS)
