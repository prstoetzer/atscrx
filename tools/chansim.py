#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Channel / receiver simulator for atscrx test signals.

Takes a complex64 baseband file at rate --in-rate, applies multipath, a carrier
offset, a sample-clock offset, band-limits and resamples to --out-rate like an
Airspy, adds white noise at a given SNR (in the 6 MHz channel) and writes
interleaved int16 IQ (cs16), the format atscrx reads by default.

Example:
  chansim.py tx.cf32 rx.cs16 --in-rate 10762237.762 --out-rate 10e6 \
      --snr 20 --cfo 2500 --ppm 15 --echo 2.5:-8:45 --echo -0.8:-14:120
"""
import argparse

import numpy as np


def kaiser_sinc_bank(ntaps, nphases, cutoff, beta=7.0):
    """Polyphase bank h[p, i] evaluating y(n+mu) = sum x[n-N/2+1+i] h(mu+N/2-1-i)."""
    bank = np.zeros((nphases + 1, ntaps))
    for p in range(nphases + 1):
        mu = p / nphases
        tau = mu + ntaps / 2 - 1 - np.arange(ntaps)
        h = 2 * cutoff * np.sinc(2 * cutoff * tau)
        r = np.clip(tau / (ntaps / 2), -1, 1)
        h *= np.i0(beta * np.sqrt(1 - r * r)) / np.i0(beta)
        bank[p] = h / h.sum()
    return bank.astype(np.float32)


def resample(x, ratio, cutoff, ntaps=48, nphases=256, chunk=1 << 20):
    """Arbitrary resampling: output sample k is taken at input time k*ratio."""
    bank = kaiser_sinc_bank(ntaps, nphases, cutoff)
    half = ntaps // 2 - 1
    xp = np.concatenate([np.zeros(ntaps, np.complex64), x, np.zeros(ntaps, np.complex64)])
    nout = int((len(x) - 1) / ratio)
    out = np.empty(nout, np.complex64)
    for s in range(0, nout, chunk):
        k = np.arange(s, min(nout, s + chunk))
        t = k * ratio
        n0 = np.floor(t).astype(np.int64)
        ph = np.rint((t - n0) * nphases).astype(np.int64)
        idx = (n0 - half + ntaps)[:, None] + np.arange(ntaps)[None, :]
        out[k] = np.sum(xp[idx] * bank[ph], axis=1)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("inp")
    ap.add_argument("out")
    ap.add_argument("--in-rate", type=float, required=True)
    ap.add_argument("--out-rate", type=float, default=10e6)
    ap.add_argument("--snr", type=float, default=30.0, help="dB, in the occupied band")
    ap.add_argument("--cfo", type=float, default=0.0, help="carrier offset, Hz")
    ap.add_argument("--ppm", type=float, default=0.0, help="receiver sample clock error, ppm")
    ap.add_argument("--echo", action="append", default=[],
                    help="delay_us:gain_dB:phase_deg (repeatable)")
    ap.add_argument("--skip", type=float, default=0.0, help="seconds to drop from the start")
    ap.add_argument("--seconds", type=float, default=0.0, help="limit output length")
    ap.add_argument("--level", type=float, default=0.12, help="output rms (full scale = 1)")
    ap.add_argument("--occupied", type=float, default=5.6e6, help="occupied bandwidth for SNR")
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()

    x = np.fromfile(a.inp, dtype=np.complex64)
    if a.skip:
        x = x[int(a.skip * a.in_rate):]
    if a.seconds:
        x = x[: int(a.seconds * a.in_rate) + 1000]
    x = x / np.sqrt(np.mean(np.abs(x[: 1 << 20]) ** 2))

    # multipath (fractional delays via the resampler kernel)
    if a.echo:
        y = x.copy()
        for e in a.echo:
            d_us, g_db, ph_deg = (float(v) for v in e.split(":"))
            d = d_us * 1e-6 * a.in_rate
            g = 10 ** (g_db / 20) * np.exp(1j * np.deg2rad(ph_deg))
            if d >= 0:
                sh = resample(x, 1.0, 0.45, ntaps=32)  # identity, then shift
                di, df = int(np.floor(d)), d - np.floor(d)
                z = np.concatenate([np.zeros(di + 1, np.complex64), sh])
                z = (1 - df) * z[1:len(x) + 1] + df * z[0:len(x)]
            else:
                di = int(np.ceil(-d))
                z = np.concatenate([x[di:], np.zeros(di, np.complex64)])
            y = y + (g * z).astype(np.complex64)
        x = y.astype(np.complex64)

    # receiver clock: an RX clock that is fast by ppm takes samples closer together in
    # transmitter time
    ratio = (a.in_rate / a.out_rate) / (1 + a.ppm * 1e-6)
    cutoff = min(0.5, 0.47 * a.out_rate / a.in_rate)  # Airspy-like anti-alias response
    y = resample(x, ratio, cutoff)
    n = np.arange(len(y))
    y = y * np.exp(2j * np.pi * a.cfo / a.out_rate * n).astype(np.complex64)
    # noise: SNR measured over the occupied band
    p_sig = np.mean(np.abs(y[: 1 << 20]) ** 2)
    rng = np.random.default_rng(a.seed)
    p_noise_total = p_sig / 10 ** (a.snr / 10) * (a.out_rate / a.occupied)
    noise = (rng.standard_normal(len(y)) + 1j * rng.standard_normal(len(y))) * np.sqrt(p_noise_total / 2)
    y = y + noise.astype(np.complex64)
    y *= a.level / np.sqrt(np.mean(np.abs(y[: 1 << 20]) ** 2))
    iq = np.empty(2 * len(y), np.int16)
    iq[0::2] = np.clip(np.rint(y.real * 32767), -32768, 32767)
    iq[1::2] = np.clip(np.rint(y.imag * 32767), -32768, 32767)
    iq.tofile(a.out)
    print(f"wrote {len(y)} samples ({len(y) / a.out_rate:.2f} s) to {a.out}")


if __name__ == "__main__":
    main()
