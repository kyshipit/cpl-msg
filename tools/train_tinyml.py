#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# 离线训练 + int8 量化 + 导出 C 头，复现 ai/model_intent_int8.h
# 用法: python3 tools/train_tinyml.py
# 依赖: 仅 numpy（服务端运行时不需要 numpy，只需要导出的 C 头）
#
# 两个必须守住的点：
#   1) 特征函数要与 ai/embed.c 逐位一致（FNV-1a / unigram 1.0 / bigram 1.5 / L2 归一化），
#      否则线上推理静默劣化，这是 TinyML 落地最常见的坑。
#   2) 导出前先用量化路径复算精度，int8 掉点超过 1 个点就调 sH 或补样本。
import os
import unicodedata

import numpy as np

IN_DIM = 64
HID = 24
CLASSES = ['greet', 'self_intro', 'time_ask', 'calc', 'knowledge', 'farewell', 'chat']

DATA = {
    'greet': ['你好', '您好', 'hi', 'hello', '在吗', '早上好', '晚上好', '打个招呼', '哈喽', '有人吗', 'hey', '初次见面'],
    'self_intro': ['你是谁', '你叫什么名字', '介绍一下你自己', '你能做什么', '你会什么', '你有什么功能',
                   '你能帮我干什么', '自我介绍', '你的能力范围'],
    'time_ask': ['现在几点', '今天几号', '今天星期几', '当前时间', '现在是什么时间', '日期是多少', '礼拜几'],
    'calc': ['算一下12加34', '帮我计算100乘以5', '3的平方是多少', '给我一个数学计算', '做一道算术题', '帮我求和', '来道算数'],
    'knowledge': ['介绍一下TCP的三次握手', 'epoll的水平触发和边缘触发区别', '什么是内存池', 'reactor模式是什么',
                  '粘包怎么处理', '介绍一下向量检索', '什么是量化推理', '进程和线程的区别', '什么是零拷贝',
                  '讲讲多路复用', '什么是IO复用', '大模型推理怎么优化'],
    'farewell': ['再见', '拜拜', '下次再聊', '我先走了', '结束对话', 'thanks', '谢谢了', '不聊了'],
    'chat': ['今天心情不错', '讲个笑话', '随便聊聊', '我好无聊', '天气怎么样', '推荐一本书',
             '我在写代码', '这个问题挺有意思', '你觉得呢', '还行吧'],
}


def fnv(bs):
    h = 0x811C9DC5
    for b in bs:
        h = ((h ^ b) * 0x01000193) & 0xFFFFFFFF
    return h


def feats(s):
    # 与 embed.c emb_extract 等价：码点 unigram(1.0) + bigram(1.5)，再 L2 归一化
    cs = [ord(c) for c in s.lower() if not unicodedata.combining(c)]
    v = np.zeros(IN_DIM, dtype=np.float64)
    for i, c in enumerate(cs):
        v[fnv(c.to_bytes(4, 'little')) % IN_DIM] += 1.0
        if i + 1 < len(cs):
            d = cs[i].to_bytes(4, 'little') + cs[i + 1].to_bytes(4, 'little')
            v[fnv(d) % IN_DIM] += 1.5
    n = np.linalg.norm(v)
    return v / n if n > 0 else v


def softmax(z):
    z = z - z.max()
    e = np.exp(z)
    return e / e.sum()


def quant(t):
    m = float(np.abs(t).max())
    s = m / 127.0 if m > 0 else 1.0
    return np.clip(np.round(t / s), -127, 127).astype(np.int8), s


def arr_i8(name, vals):
    out = ['static const int8_t %s[%d] = {' % (name, len(vals))]
    for i in range(0, len(vals), 16):
        out.append('    ' + ', '.join('%d' % v for v in vals[i:i + 16]) + ',')
    out.append('};')
    return '\n'.join(out)


def arr_f32(name, vals):
    out = ['static const float %s[%d] = {' % (name, len(vals))]
    for i in range(0, len(vals), 8):
        out.append('    ' + ', '.join('%.9ff' % v for v in vals[i:i + 8]) + ',')
    out.append('};')
    return '\n'.join(out)


def main():
    X, Y = [], []
    for ci, name in enumerate(CLASSES):
        for w in DATA[name]:
            X.append(feats(w))
            Y.append(ci)
    X = np.array(X)
    Y = np.array(Y, dtype=np.int64)

    rng = np.random.default_rng(11)
    W1 = rng.normal(0, 0.02, (HID, IN_DIM))
    b1 = np.zeros(HID)
    W2 = rng.normal(0, 0.02, (len(CLASSES), HID))
    b2 = np.zeros(len(CLASSES))

    def fwd(x):
        return W2 @ np.maximum(W1 @ x + b1, 0) + b2

    lr = 0.6
    idx = np.arange(len(X))
    for _ in range(2000):
        rng.shuffle(idx)
        for i in idx:
            x = X[i]
            a1 = W1 @ x + b1
            h = np.maximum(a1, 0)
            dz = softmax(fwd(x))
            dz[int(Y[i])] -= 1.0
            da1 = (W2.T @ dz) * (a1 > 0)
            W1 -= lr * np.outer(da1, x)
            b1 -= lr * da1
            W2 -= lr * np.outer(dz, h)
            b2 -= lr * dz

    pred = np.array([int(np.argmax(fwd(x))) for x in X])
    print('float train acc = %.4f (n=%d)' % ((pred == Y).mean(), len(X)))

    W1q, sW1 = quant(W1)
    W2q, sW2 = quant(W2)
    sX = 1.0 / 127.0
    hmax = max(float(np.maximum(W1 @ x + b1, 0).max()) for x in X)
    sH = hmax / 127.0

    def fwd_q(x):
        xq = np.clip(np.round(x / sX), -127, 127).astype(np.int64)
        a1 = W1q.astype(np.int64) @ xq
        hq = np.clip(np.round(np.maximum(a1 * (sX * sW1) + b1, 0) / sH), 0, 127).astype(np.int64)
        return (W2q.astype(np.int64) @ hq) * (sH * sW2) + b2

    pq = np.array([int(np.argmax(fwd_q(x))) for x in X])
    print('int8 train acc  = %.4f, argmax agree with float = %.4f' % ((pq == Y).mean(), (pq == pred).mean()))
    for ci, nm in enumerate(CLASSES):
        m = Y == ci
        print('    %-11s %d/%d' % (nm, int((pq[m] == ci).sum()), int(m.sum())))

    dst = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'ai', 'model_intent_int8.h')
    parts = [
        '/**',
        ' * model_intent_int8.h  --  由 tools/train_tinyml.py 自动导出，请勿手工编辑',
        ' * int8 量化意图分类 TinyML 模型：in(64) -> dense(24,relu) -> dense(7,softmax)',
        ' * 输入为 ai/embed.c 产出的 L2 归一化 char-ngram 哈希特征',
        ' */',
        '#ifndef MODEL_INTENT_INT8_H',
        '#define MODEL_INTENT_INT8_H',
        '',
        '#include <stdint.h>',
        '',
        '#define TML_IN_DIM     %d' % IN_DIM,
        '#define TML_HID_DIM    %d' % HID,
        '#define TML_NUM_CLASS  %d' % len(CLASSES),
        '',
        '/* 各层量化 scale：真实值 = 量化值 * scale */',
        '#define TML_SCALE_X    %.9ff' % sX,
        '#define TML_SCALE_W1   %.9ff' % sW1,
        '#define TML_SCALE_H    %.9ff' % sH,
        '#define TML_SCALE_W2   %.9ff' % sW2,
        '',
        arr_i8('TML_W1', W1q.reshape(-1).tolist()),
        arr_f32('TML_B1', b1.astype(np.float32).tolist()),
        arr_i8('TML_W2', W2q.reshape(-1).tolist()),
        arr_f32('TML_B2', b2.astype(np.float32).tolist()),
        '',
        '/* 意图类别名，下标与 logits 一致；ai_backend.c 里的枚举顺序必须与此对齐 */',
        'static const char *const TML_CLASS_NAME[TML_NUM_CLASS] = {',
        '    ' + ', '.join('"%s"' % c for c in CLASSES) + ',',
        '};',
        '',
        '#endif',
    ]
    with open(dst, 'w', encoding='utf-8') as f:
        f.write('\n'.join(parts) + '\n')
    print('exported ->', dst)


if __name__ == '__main__':
    main()
