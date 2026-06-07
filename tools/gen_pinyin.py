#!/usr/bin/env python3
# 生成字符级拼音 IME 词典 C 头文件 (无声调, 候选按字频排序)
# 数据: pypinyin (字->拼音, 含多音) + wordfreq (字频, 决定取舍与排序)
import sys, re
import wordfreq
from pypinyin import pinyin, Style
from opencc import OpenCC

_t2s = OpenCC('t2s')
def is_simplified(ch):
    # 繁→简后若变化, 说明是繁体形 → 丢弃 (只留简体, 用户要简体中文)
    return _t2s.convert(ch) == ch

def build(topn):
    # 1) 候选字宇宙: CJK 基本区, 仅简体, 按字频降序, 取前 topn
    cand = []
    for cp in range(0x4E00, 0xA000):
        ch = chr(cp)
        if not is_simplified(ch):
            continue
        z = wordfreq.zipf_frequency(ch, 'zh')
        if z > 0:
            cand.append((z, ch))
    cand.sort(reverse=True)            # 高频在前
    cand = cand[:topn]

    # 2) 按音节分桶, 桶内保持字频降序 (因 cand 已降序遍历)
    buckets = {}                       # syllable -> [codepoint,...]
    for _, ch in cand:
        for rd in pinyin(ch, heteronym=True, style=Style.NORMAL):
            for syl in rd:
                if not re.fullmatch(r'[a-z]+', syl):
                    continue           # 跳过含非 a-z 的异常读音
                b = buckets.setdefault(syl, [])
                cp = ord(ch)
                if cp not in b:
                    b.append(cp)
    return buckets

def emit(buckets):
    syls = sorted(buckets.keys())
    flat = []                          # 所有候选码点, 按音节顺序拼接
    offs, cnts = [], []
    for s in syls:
        offs.append(len(flat))
        chars = buckets[s]
        cnts.append(len(chars))
        flat.extend(chars)

    # 体积估算: 音节串 + 偏移表(u16) + 计数表(u8) + 码点表(u16)
    syl_bytes  = sum(len(s) + 1 for s in syls)      # 含 \0
    off_bytes  = len(offs) * 2
    cnt_bytes  = len(cnts) * 1
    char_bytes = len(flat) * 2
    total = syl_bytes + off_bytes + cnt_bytes + char_bytes

    lines = []
    lines.append('// 自动生成, 勿手改。 字符级拼音 IME 词典 (无声调, 候选按字频降序)')
    lines.append('// 由 tools/gen_pinyin.py 生成')
    lines.append('#pragma once')
    lines.append('#include <stdint.h>')
    lines.append(f'#define PY_SYL_COUNT {len(syls)}')
    lines.append(f'#define PY_CHAR_COUNT {len(flat)}')
    # 音节表 (定长 7 字节: 最长拼音如 "zhuang"=6 + \0)
    maxlen = max(len(s) for s in syls)
    assert maxlen <= 6, maxlen
    lines.append('static const char PY_SYL[PY_SYL_COUNT][7] = {')
    lines.append('  ' + ', '.join(f'"{s}"' for s in syls))
    lines.append('};')
    lines.append('static const uint16_t PY_OFF[PY_SYL_COUNT] = {')
    lines.append('  ' + ', '.join(str(x) for x in offs))
    lines.append('};')
    lines.append('static const uint8_t PY_CNT[PY_SYL_COUNT] = {')
    lines.append('  ' + ', '.join(str(min(x,255)) for x in cnts))
    lines.append('};')
    lines.append('static const uint16_t PY_CHARS[PY_CHAR_COUNT] = {')
    body = ', '.join(f'0x{c:04X}' for c in flat)
    lines.append('  ' + body)
    lines.append('};')
    return '\n'.join(lines) + '\n', total, len(syls), len(flat)

if __name__ == '__main__':
    # 先打印各档位体积, 供选覆盖范围
    for n in (3000, 4000, 6000):
        b = build(n)
        _, total, ns, nc = emit(b)
        print(f'topN={n:5d} -> 音节 {ns}, 候选码点 {nc}, 词典体积 ~{total/1024:.1f} KB')

    # 默认生成 4000 字档
    target = int(sys.argv[1]) if len(sys.argv) > 1 else 4000
    out, total, ns, nc = emit(build(target))
    with open('pinyin_ime.h', 'w', encoding='utf-8') as f:
        f.write(out)
    print(f'\n已写 pinyin_ime.h (topN={target}, {ns} 音节, {nc} 候选, ~{total/1024:.1f} KB)')
