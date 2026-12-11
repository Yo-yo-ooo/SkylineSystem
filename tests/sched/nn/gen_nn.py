#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: GPL-2.0-only
"""
gen_nn.py — 训练 / 量化 / 导出 SkylineSystem 调度意图分类器（NN v1）

产物：tests/sched/nn/nn_weights.h
  - 定点权重（int8 + per-tensor Q15 重量化比例 + acc 域 bias）
  - snn_model_t 实例 snn_model_v1
  - golden 向量（输入/期望 cls/esc），供 C 侧验证逐位一致

数值契约与 kernel/include/kmod/contracts/sched_nn.h 一一对应：
  x_real = s_x * x_q, w_real = s_w * w_q, acc = Σ x_q w_q + b_q
  real_out = s_x * s_w * acc,  y_q = real_out / s_out
  mul = round(s_x*s_w/s_out * 2^15), b_q = round(b_real/(s_x*s_w))
  末层不重量化，直接输出 raw acc（argmax 对正比例不变）
  舍入一律 floor(x+0.5)（不用 Python 的 banker's rounding）

注意：本脚本用**合成分布**，只验证流水线/量化损失/级联覆盖率。
绝对精度不可迁移到真机；真机精度必须用真机 trace 重训——QEMU/TCG 的
时间是假的（见 README 3.1 关于 PIT 冻结与 TSC 兜底的说明）。
"""
import json
import os
import numpy as np

RNG = np.random.default_rng(20261211)
OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "nn_weights.h")

F, HS, HD = 16, 8, 4
T = F + HS * HD
C = 8
G, H1, H2 = 16, 64, 32
SHIFT = 15

CLASSES = ["CURSOR", "AUDIO", "UI_EVENT", "GAME",
           "BATCH", "COMPILER", "SHELL", "KWORKER"]

# 16 维类中心（归一化 [-1,1]）：wake_period sleep_ratio rq_depth lag weight
# slice_used ipc llc yield oncpu pinned prio dispatch preempt idle wait
MU = np.array([
    [-0.72,  0.88, -0.92,  0.00, -0.20,  0.22, -0.40, 0.0,  0.83, -0.88, -1.0,  0.10,  0.68,  0.82,  0.52, -0.84],
    [-0.25,  0.62, -0.72,  0.05, -0.10,  0.48, -0.05, 0.0,  0.35, -0.48, -1.0,  0.20,  0.40,  0.25,  0.30, -0.55],
    [-0.02,  0.80, -0.62, -0.05,  0.00,  0.18, -0.28, 0.0,  0.70, -0.74, -1.0,  0.10,  0.55,  0.48,  0.40, -0.70],
    [ 0.02,  0.16, -0.50,  0.10,  0.22,  0.72,  0.42, 0.0, -0.62,  0.55, -1.0,  0.55,  0.45,  0.12, -0.15, -0.25],
    [ 0.80, -0.90,  0.05,  0.32, -0.10,  0.90,  0.65, 0.0, -0.85,  0.90, -1.0,  0.05, -0.50, -0.28, -0.60,  0.55],
    [ 0.32, -0.22,  0.50,  0.18,  0.08,  0.78,  0.42, 0.0, -0.45,  0.70, -1.0,  0.10, -0.15, -0.08, -0.35,  0.10],
    [ 0.06,  0.92, -0.85, -0.08,  0.04,  0.12, -0.55, 0.0,  0.76, -0.88, -1.0,  0.10,  0.18,  0.30,  0.55, -0.86],
    [-0.88,  0.50, -0.80,  0.14,  0.32,  0.28,  0.08, 0.0,  0.08, -0.35,  1.0, -0.35,  0.86,  0.18,  0.28, -0.50],
])
# 类内噪声：调大到 float 精度落在 ~0.90（真实意图分类的现实区间）
SIG = np.array([0.20, 0.17, 0.18, 0.20, 0.18, 0.22, 0.22, 0.0,
                0.20, 0.19, 0.0, 0.14, 0.22, 0.22, 0.22, 0.22]) * 1.35

# 全局潜因子：所有类沿同一方向漂移，制造"类间沿工作负载强度连续过渡"的
# 真实重叠（纯独立高斯噪声会让 16 维任务过于可分，量化损失被淹没）。
U_DIR = np.array([0.30, -0.22, 0.18, 0.10, 0.05, 0.22, 0.26, 0.0,
                  -0.24, 0.28, 0.0, 0.02, 0.16, 0.12, -0.18, 0.14])


def gen(n_per_class):
    xs, ys = [], []
    for c in range(C):
        drift = RNG.normal(0, 0.10, size=(n_per_class, 1))
        u = RNG.normal(0, 0.42, size=(n_per_class, 1))
        x = MU[c] + drift + u * U_DIR + RNG.normal(0, 1.0, size=(n_per_class, F)) * SIG
        x[:, 5] += 0.20 * x[:, 1]
        x[:, 9] += 0.18 * (1.0 - x[:, 0])
        x[:, 13] += 0.12 * x[:, 2]
        h = np.zeros((n_per_class, HS, HD), dtype=np.float32)
        base = np.stack([x[:, 0], x[:, 5], x[:, 6], x[:, 15]], axis=1)
        for s in range(HS):
            base = 0.72 * base + 0.28 * (MU[c][[0, 5, 6, 15]] +
                                         RNG.normal(0, 0.34, (n_per_class, HD)))
            h[:, s, :] = base
        h += RNG.normal(0, 0.10, h.shape)
        xs.append(np.concatenate([x, h.reshape(n_per_class, -1)], axis=1))
        ys.append(np.full(n_per_class, c))
    X = np.concatenate(xs).astype(np.float32)
    y = np.concatenate(ys).astype(np.int64)
    p = RNG.permutation(len(y))
    return np.clip(X[p], -1, 1), y[p]


class MLP:
    def __init__(self, dims):
        self.W, self.b = [], []
        for i in range(len(dims) - 1):
            self.W.append(RNG.normal(0, np.sqrt(2.0 / dims[i]),
                                     (dims[i], dims[i + 1])).astype(np.float32))
            self.b.append(np.zeros(dims[i + 1], dtype=np.float32))

    def fwd(self, X, cache=False):
        a, zs = X, []
        for i, (W, b) in enumerate(zip(self.W, self.b)):
            z = a @ W + b
            zs.append((a, z))
            a = np.maximum(z, 0) if i < len(self.W) - 1 else z
        return (a, zs) if cache else a

    def fit(self, X, y, epochs=140, bs=256, lr=3e-3):
        n, L = len(y), len(self.W)
        mW = [np.zeros_like(w) for w in self.W]; vW = [np.zeros_like(w) for w in self.W]
        mb = [np.zeros_like(b) for b in self.b]; vb = [np.zeros_like(b) for b in self.b]
        t = 0
        for ep in range(epochs):
            idx = RNG.permutation(n)
            for s in range(0, n, bs):
                bi = idx[s:s + bs]
                xb, yb = X[bi], y[bi]
                out, zs = self.fwd(xb, True)
                out = out - out.max(1, keepdims=True)
                p = np.exp(out); p /= p.sum(1, keepdims=True)
                g = p.copy(); g[np.arange(len(yb)), yb] -= 1.0; g /= len(yb)
                for i in range(L - 1, -1, -1):
                    a_in, z = zs[i]
                    gW = a_in.T @ g; gb = g.sum(0)
                    if i:
                        g = (g @ self.W[i].T) * (zs[i - 1][1] > 0)
                    t += 1
                    for (P, M, V, G_) in ((self.W[i], mW[i], vW[i], gW),
                                          (self.b[i], mb[i], vb[i], gb)):
                        M *= 0.9; M += 0.1 * G_
                        V *= 0.999; V += 0.001 * G_ * G_
                        mh = M / (1 - 0.9 ** t); vh = V / (1 - 0.999 ** t)
                        P -= lr * mh / (np.sqrt(vh) + 1e-8)
            if ep % 45 == 44:
                print(f"  epoch {ep+1:3d}  loss={self._loss(X, y):.4f}")
        return self

    def _loss(self, X, y):
        o = self.fwd(X); o = o - o.max(1, keepdims=True)
        p = np.exp(o); p /= p.sum(1, keepdims=True)
        return float(-np.log(p[np.arange(len(y)), y] + 1e-12).mean())


def qround(v):
    return int(np.floor(v + 0.5))


def quantize_chain(X, Ws, bs, relus):
    """按部署语义逐层量化 + 标定，返回 (layers, logits)。
    layers[i] = (Wq[out][in], bq, mul, s_in, s_w, s_out)"""
    s_in = 1.0 / 127.0
    xq = np.clip(np.floor(X * 127.0 + 0.5), -127, 127).astype(np.int32)
    layers = []
    for i, (W, b, relu) in enumerate(zip(Ws, bs, relus)):
        s_w = max(float(np.abs(W).max()) / 127.0, 1e-9)
        Wq = np.clip(np.floor(W.T / s_w + 0.5), -127, 127).astype(np.int8)
        bq = np.floor(b / (s_in * s_w) + 0.5).astype(np.int32)
        acc = xq.astype(np.int64) @ Wq.astype(np.int64).T + bq   # [n][out]
        real = acc * (s_in * s_w)
        last = (i == len(Ws) - 1)
        if last:
            layers.append((Wq, bq, 1, s_in, s_w, None))
            return layers, acc
        pos = np.maximum(real, 0.0) if relu else real
        s_out = max(float(np.abs(pos).max()) / 127.0, 1e-9)
        mul = max(1, min(qround(s_in * s_w / s_out * (1 << SHIFT)), 1 << 20))
        y = (acc * mul + (1 << (SHIFT - 1))) >> SHIFT
        if relu:
            y = np.maximum(y, 0)
        xq = np.clip(y, -127, 127).astype(np.int32)
        layers.append((Wq, bq, mul, s_in, s_w, s_out))
        s_in = s_out
    return layers, None


def run_chain(layers, X):
    xq = np.clip(np.floor(X * 127.0 + 0.5), -127, 127).astype(np.int64)
    for i, (Wq, bq, mul, _, _, _) in enumerate(layers):
        acc = xq @ Wq.astype(np.int64).T + bq
        if i == len(layers) - 1:
            return acc
        y = (acc * mul + (1 << (SHIFT - 1))) >> SHIFT
        y = np.maximum(y, 0)
        xq = np.clip(y, -127, 127)
    return None


def carr(name, a, ctype="int8_t"):
    flat = np.asarray(a).reshape(-1)
    rows = []
    for i in range(0, len(flat), 24):
        rows.append("    " + ",".join(str(int(v)) for v in flat[i:i + 24]))
    return f"static const {ctype} {name}[{len(flat)}] = {{\n" + ",\n".join(rows) + "\n};\n"


def main():
    Xtr, ytr = gen(4200)
    Xte, yte = gen(1200)
    print(f"data: train={Xtr.shape} test={Xte.shape}")

    gate = MLP([F, G, C]).fit(Xtr[:, :F], ytr, epochs=130)
    full = MLP([T, H1, H2, C]).fit(Xtr, ytr, epochs=150)
    # 对照：同样的 16-64-32-8 深度，但**不给历史窗口** —— 用来把
    # "更强"归因到信息（历史）而不是参数量。
    nohist = MLP([F, H1, H2, C]).fit(Xtr[:, :F], ytr, epochs=150)

    acc_gate_f = float((gate.fwd(Xte[:, :F]).argmax(1) == yte).mean())
    acc_full_f = float((full.fwd(Xte).argmax(1) == yte).mean())
    acc_noh_f = float((nohist.fwd(Xte[:, :F]).argmax(1) == yte).mean())
    print(f"float acc: gate={acc_gate_f:.4f} nohist={acc_noh_f:.4f} full={acc_full_f:.4f}")

    gl, lg_g = quantize_chain(Xtr[:, :F], gate.W, gate.b, [True, False])
    fl, lg_f = quantize_chain(Xtr, full.W, full.b, [True, True, False])
    gq, fq = run_chain(gl, Xte[:, :F]), run_chain(fl, Xte)
    acc_gate_q = float((gq.argmax(1) == yte).mean())
    acc_full_q = float((fq.argmax(1) == yte).mean())
    print(f"int8 acc : gate={acc_gate_q:.4f} full={acc_full_q:.4f}")

    srt = np.sort(gq, axis=1)
    marg = srt[:, -1] - srt[:, -2]
    ESC_RATE = 0.22                       # 目标：78% 由 Gate 终结
    tau = int(np.quantile(marg, ESC_RATE))   # 低 margin -> 升级
    esc = marg < tau
    cover = float(1.0 - esc.mean())
    pred = np.where(esc, fq.argmax(1), gq.argmax(1))
    acc_cas = float((pred == yte).mean())
    print(f"cascade  : tau={tau} cover={cover:.3f} acc={acc_cas:.4f}")

    mac_g, mac_f = F * G + G * C, T * H1 + H1 * H2 + H2 * C
    print(f"MAC: gate={mac_g} full={mac_f} expected={mac_g + esc.mean()*mac_f:.0f}")

    body = ["// 由 tests/sched/nn/gen_nn.py 生成, 勿手改",
            "// 合成数据训练; 真机部署前必须用真机 trace 重训。",
            "#ifndef _SKY_NN_WEIGHTS_H_", "#define _SKY_NN_WEIGHTS_H_",
            '#include "kmod/contracts/sched_nn.h"', ""]

    def emit(name, lay, dims, flags):
        Wq, bq, mul, _, _, _ = lay
        assert Wq.shape == dims, (name, Wq.shape, dims)
        s = carr(f"{name}_w", Wq)                      # 已是 [out][in]
        s += carr(f"{name}_b", bq, "int32_t")
        s += (f"static const snn_layer_t {name} = {{ {name}_w, {name}_b, {mul}, "
              f"{dims[1]}u, {dims[0]}u, SNN_REQUANT_SHIFT, {flags} }};\n")
        return s

    body.append(emit("g_l1", gl[0], (G, F), "SNN_LF_RELU"))
    body.append(emit("g_l2", gl[1], (C, G), "0u"))
    body.append(emit("f_l1", fl[0], (H1, T), "SNN_LF_RELU"))
    body.append(emit("f_l2", fl[1], (H2, H1), "SNN_LF_RELU"))
    body.append(emit("f_l3", fl[2], (C, H2), "0u"))
    body.append(f"static const snn_model_t snn_model_v1 = {{\n"
                f"    g_l1, g_l2, f_l1, f_l2, f_l3, {tau}, {int(cover*1024)}u\n}};\n")

    gi = RNG.choice(len(yte), 16, replace=False)
    body.append("#define SNN_GOLDEN_N 16")
    body.append(carr("snn_golden_x",
                     np.clip(np.floor(Xte[gi] * 127.0 + 0.5), -127, 127).astype(np.int32)))
    body.append(carr("snn_golden_cls", pred[gi].astype(np.int32), "int32_t"))
    body.append(carr("snn_golden_esc", esc[gi].astype(np.int32), "int32_t"))
    body.append(carr("snn_golden_lg",
                     np.where(esc[gi, None], fq[gi], gq[gi]).astype(np.int32),
                     "int32_t"))
    pi = RNG.choice(len(yte), 512, replace=False)
    body.append("#define SNN_POOL_N 512")
    body.append(carr("snn_pool_x",
                     np.clip(np.floor(Xte[pi] * 127.0 + 0.5), -127, 127).astype(np.int32)))
    body.append(carr("snn_pool_esc", esc[pi].astype(np.int32), "int32_t"))
    body.append("#endif")
    with open(OUT, "w", encoding="utf-8") as f:
        f.write("\n".join(body))
    print(f"wrote {OUT} ({os.path.getsize(OUT)} bytes)")

    print(json.dumps({
        "acc_float": {"gate": acc_gate_f, "full": acc_full_f},
        "acc_int8": {"gate": acc_gate_q, "full": acc_full_q, "cascade": acc_cas},
        "cover": cover, "tau": tau,
        "mac": {"gate": mac_g, "full": mac_f},
    }))


if __name__ == "__main__":
    main()
