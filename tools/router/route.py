#!/usr/bin/env python3
"""Gateway question router: baseline, training, census scoring and weight export (numpy only).

usage:
  route.py baseline            TF-IDF cosine baseline on the census (no training)
  route.py overlap             census questions sharing a word 3-gram with training data (count only)
  route.py train               pick epochs on a dev split of train.jsonl, retrain on all of it, save model.npz
  route.py score <arm>         score model.npz (arm 'bag') or the baseline (arm 'tfidf') on the census, once
  route.py threshold           choose askd's answer threshold on the dev split (training data only)
  route.py export <file> [npz] write model.npz (or npz) as the binary file the gateway's C router reads
  route.py parity <file> [npz] reference logits for the C router's parity test (training and odd questions)
  route.py ask "<question>"    route one question with model.npz

Features (identical in gateway/askd.c): lower-case words split on anything but a-z and 0-9; word
uni- and bigrams; character 3- to 5-grams of each word with '<' and '>' around it; each hashed with
32-bit FNV-1a into BUCKETS buckets. Model: mean of the features' embeddings -> ReLU layer -> tools.
"""
import json
import math
import os
import re
import struct
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
BUCKETS, DIM, HIDDEN = 16384, 64, 64
SEED = 20261114


def load(name):
    with open(os.path.join(HERE, name), encoding='utf-8') as f:
        return json.load(f) if name.endswith('.json') else [json.loads(line) for line in f if line.strip()]


def fnv1a(s):
    h = 0x811C9DC5
    for b in s.encode('utf-8'):
        h = ((h ^ b) * 0x01000193) & 0xFFFFFFFF
    return h


def words(q):
    return re.findall(r'[a-z0-9]+', q.lower())


def features(q):
    w = words(q)
    feats = [f'w:{x}' for x in w] + [f'b:{a} {b}' for a, b in zip(w, w[1:])]
    for x in w:
        s = f'<{x}>'
        for n in (3, 4, 5):
            feats += [f'c:{s[i:i + n]}' for i in range(len(s) - n + 1)]
    return [fnv1a(f) % BUCKETS for f in feats] or [0]


def wilson(k, n, z=1.96):
    if n == 0:
        return (0.0, 0.0)
    p = k / n
    d = 1 + z * z / n
    c = (p + z * z / (2 * n)) / d
    h = z * math.sqrt(p * (1 - p) / n + z * z / (4 * n * n)) / d
    return (round(c - h, 3), round(c + h, 3))


# ---- baseline ----

def tfidf_ranker(catalog):
    docs = [words(t['name'].replace('_', ' ') + ' ' + t['description']) for t in catalog]
    df = {}
    for d in docs:
        for x in set(d):
            df[x] = df.get(x, 0) + 1
    idf = {x: math.log((1 + len(docs)) / (1 + c)) + 1 for x, c in df.items()}

    def vec(ws):
        v = {}
        for x in ws:
            if x in idf:
                v[x] = v.get(x, 0) + idf[x]
        n = math.sqrt(sum(a * a for a in v.values())) or 1.0
        return {k: a / n for k, a in v.items()}

    dv = [vec(d) for d in docs]

    def rank(q):
        qv = vec(words(q))
        scores = [sum(qv.get(k, 0) * a for k, a in d.items()) for d in dv]
        return list(np.argsort(-np.array(scores), kind='stable'))
    return rank


# ---- model ----

class Bag:
    def __init__(self, ntools, rng):
        self.E = rng.normal(0, 0.1, (BUCKETS, DIM)).astype(np.float32)
        self.W1 = (rng.normal(0, 1, (DIM, HIDDEN)) / math.sqrt(DIM)).astype(np.float32)
        self.b1 = np.zeros(HIDDEN, np.float32)
        self.W2 = (rng.normal(0, 1, (HIDDEN, ntools)) / math.sqrt(HIDDEN)).astype(np.float32)
        self.b2 = np.zeros(ntools, np.float32)

    def params(self):
        return ['E', 'W1', 'b1', 'W2', 'b2']

    def forward(self, ids):
        x = self.E[ids].mean(0)
        a = x @ self.W1 + self.b1
        h = np.maximum(a, 0)
        return x, a, h, h @ self.W2 + self.b2

    def logits(self, q):
        return self.forward(features(q))[3]


def softmax(z):
    z = z - z.max()
    e = np.exp(z)
    return e / e.sum()


def train_model(rows, tools, epochs, rng, lr=0.01):
    m = Bag(len(tools), rng)
    data = [(features(r['q']), tools.index(r['tool'])) for r in rows]
    state = {p: (np.zeros_like(getattr(m, p)), np.zeros_like(getattr(m, p))) for p in m.params()}
    t = 0
    b1_, b2_, eps = 0.9, 0.999, 1e-8
    for _ in range(epochs):
        for i in rng.permutation(len(data)):
            ids, y = data[i]
            x, a, h, z = m.forward(ids)
            g = softmax(z)
            g[y] -= 1.0
            grads = {'W2': np.outer(h, g), 'b2': g}
            gh = (m.W2 @ g) * (a > 0)
            grads['W1'] = np.outer(x, gh)
            grads['b1'] = gh
            gx = m.W1 @ gh
            t += 1
            for p in ('W1', 'b1', 'W2', 'b2'):
                mo, ve = state[p]
                mo *= b1_
                mo += (1 - b1_) * grads[p]
                ve *= b2_
                ve += (1 - b2_) * grads[p] ** 2
                getattr(m, p)[...] -= lr * (mo / (1 - b1_ ** t)) / (np.sqrt(ve / (1 - b2_ ** t)) + eps)
            # sparse Adam on the embedding rows that were used
            uniq, counts = np.unique(ids, return_counts=True)
            ge = np.outer(counts / len(ids), gx).astype(np.float32)
            mo, ve = state['E']
            mo[uniq] = b1_ * mo[uniq] + (1 - b1_) * ge
            ve[uniq] = b2_ * ve[uniq] + (1 - b2_) * ge ** 2
            m.E[uniq] -= lr * (mo[uniq] / (1 - b1_ ** t)) / (np.sqrt(ve[uniq] / (1 - b2_ ** t)) + eps)
    return m


def accuracy(rank_fn, rows, tools):
    top1 = top2 = 0
    for r in rows:
        order = rank_fn(r['q'])
        y = tools.index(r['tool'])
        top1 += int(order[0] == y)
        top2 += int(y in order[:2])
    return int(top1), int(top2)


def model_ranker(m):
    return lambda q: list(np.argsort(-m.logits(q), kind='stable'))


def save(m, tools, epochs, path):
    np.savez(path, E=m.E, W1=m.W1, b1=m.b1, W2=m.W2, b2=m.b2, tools=np.array(tools), epochs=epochs)


def restore(path):
    z = np.load(path)
    m = Bag(len(z['tools']), np.random.default_rng(0))
    for p in m.params():
        setattr(m, p, z[p])
    return m, [str(t) for t in z['tools']]


def main(argv):
    catalog = load('catalog.json')
    tools = [t['name'] for t in catalog]
    cmd = argv[0] if argv else ''
    if cmd == 'overlap':
        train = load('train.jsonl')
        tri = set()
        for r in train:
            w = words(r['q'])
            tri |= {tuple(w[i:i + 3]) for i in range(len(w) - 2)}
        census = load('census.jsonl')
        n = sum(1 for r in census if any(tuple(words(r['q'])[i:i + 3]) in tri for i in range(len(words(r['q'])) - 2)))
        print(f'{n} of {len(census)} census questions share a word 3-gram with the training data')
    elif cmd == 'train':
        rows = load('train.jsonl')
        rng = np.random.default_rng(SEED)
        idx = rng.permutation(len(rows))
        dev = [rows[i] for i in idx[:len(rows) // 5]]
        fit = [rows[i] for i in idx[len(rows) // 5:]]
        best = None
        for epochs in (5, 10, 20, 30):
            m = train_model(fit, tools, epochs, np.random.default_rng(SEED))
            t1, t2 = accuracy(model_ranker(m), dev, tools)
            print(f'dev: {epochs} epochs -> top-1 {t1}/{len(dev)}, top-2 {t2}/{len(dev)}')
            if best is None or t1 > best[1]:
                best = (epochs, t1)
        m = train_model(rows, tools, best[0], np.random.default_rng(SEED))
        save(m, tools, best[0], os.path.join(HERE, 'model.npz'))
        print(f'trained on all {len(rows)} rows for {best[0]} epochs -> model.npz')
    elif cmd == 'baseline' or cmd == 'score':
        arm = 'tfidf' if cmd == 'baseline' else argv[1]
        out = os.path.join(HERE, 'results', f'score-{arm}.json')
        if os.path.exists(out):
            sys.exit(f'{out} exists: the census is scored once per arm')
        rank = tfidf_ranker(catalog) if arm == 'tfidf' else model_ranker(restore(os.path.join(HERE, 'model.npz'))[0])
        census = load('census.jsonl')
        t1, t2 = accuracy(rank, census, tools)
        n = len(census)
        res = {'arm': arm, 'n': n, 'top1': t1, 'top2': t2, 'top1_ci95': wilson(t1, n), 'top2_ci95': wilson(t2, n),
               'gates': {'top1>=48': t1 >= 48, 'top2>=54': t2 >= 54},
               'wrong': [{'q': r['q'], 'want': r['tool'], 'got': tools[rank(r['q'])[0]]}
                         for r in census if tools[rank(r['q'])[0]] != r['tool']]}
        os.makedirs(os.path.dirname(out), exist_ok=True)
        with open(out, 'w', encoding='utf-8', newline='\n') as f:
            json.dump(res, f, indent=1)
        print(json.dumps({k: v for k, v in res.items() if k != 'wrong'}))
    elif cmd == 'threshold':
        rows = load('train.jsonl')
        epochs = int(np.load(argv[1] if len(argv) > 1 else os.path.join(HERE, 'model.npz'))['epochs'])
        rng = np.random.default_rng(SEED)
        idx = rng.permutation(len(rows))
        dev = [rows[i] for i in idx[:len(rows) // 5]]
        fit = [rows[i] for i in idx[len(rows) // 5:]]
        m = train_model(fit, tools, epochs, np.random.default_rng(SEED))
        scored = []
        for r in dev:
            p = softmax(m.logits(r['q']))
            scored.append((float(p.max()), int(p.argmax()) == tools.index(r['tool'])))
        chosen = None
        for k in range(30, 95, 5):
            t = k / 100
            ans = [ok for pm, ok in scored if pm >= t]
            right = sum(ans)
            print(f'T={t:.2f}: answers {len(ans)}/{len(dev)}, right {right}/{len(ans)}'
                  + (f' ({right / len(ans):.0%})' if ans else ''))
            if chosen is None and ans and right / len(ans) >= 0.9:
                chosen = t
        print(f'chosen T = {chosen}' if chosen else 'no T reaches 90 % on dev')
    elif cmd == 'parity':
        m, names = restore(argv[2] if len(argv) > 2 else os.path.join(HERE, 'model.npz'))
        odd = ['', '   ', '?!', 'PUMP-1/SPEED-COMMAND', 'why is the pump stuck at 40% -- who set that??',
               'café résumé naïve ℃ 空調', 'x' * 300, 'a b c d e f g h i j k l m n o p',
               'tab\tseparated\twords', 'AHU-1 supply air temp vs setpoint, 3h forecast of SA1 demand']
        qs = [r['q'] for r in load('train.jsonl')] + odd
        with open(argv[1], 'w', encoding='utf-8', newline='\n') as f:
            for q in qs:
                z = m.logits(q)
                f.write(q.replace('\t', ' ').replace('\n', ' ') + '\t' + str(int(np.argmax(z))) + '\t'
                        + ' '.join(f'{v:.6f}' for v in z) + '\n')
        print(f'wrote {len(qs)} questions to {argv[1]}')
    elif cmd == 'export':
        m, names = restore(argv[2] if len(argv) > 2 else os.path.join(HERE, 'model.npz'))
        with open(argv[1], 'wb') as f:
            f.write(b'QGR1' + struct.pack('<5I', BUCKETS, DIM, HIDDEN, len(names), SEED))
            for a in (m.E, m.W1, m.b1, m.W2, m.b2):
                f.write(np.ascontiguousarray(a, dtype='<f4').tobytes())
            f.write(('\n'.join(names) + '\n').encode())
        print(f'wrote {argv[1]}: {os.path.getsize(argv[1])} bytes')
    elif cmd == 'ask':
        m, names = restore(os.path.join(HERE, 'model.npz'))
        p = softmax(m.logits(argv[1]))
        for i in np.argsort(-p)[:3]:
            print(f'{names[i]:20s} {p[i]:.3f}')
    else:
        sys.exit(__doc__)


if __name__ == '__main__':
    main(sys.argv[1:])
