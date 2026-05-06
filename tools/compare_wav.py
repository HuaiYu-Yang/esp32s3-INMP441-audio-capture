from __future__ import annotations

import argparse
import hashlib
import math
import struct
import wave
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt


def read_wav(path: Path) -> dict:
    with wave.open(str(path), "rb") as wf:
        params = {
            "channels": wf.getnchannels(),
            "sampwidth": wf.getsampwidth(),
            "framerate": wf.getframerate(),
            "nframes": wf.getnframes(),
            "comptype": wf.getcomptype(),
            "compname": wf.getcompname(),
        }
        raw_frames = wf.readframes(wf.getnframes())

    if params["sampwidth"] != 2:
        raise ValueError(f"Only 16-bit PCM WAV is supported: {path}")

    sample_count = params["nframes"] * params["channels"]
    samples = struct.unpack(f"<{sample_count}h", raw_frames)
    return {
        "path": path,
        "params": params,
        "raw_frames": raw_frames,
        "samples": samples,
        "sha256": hashlib.sha256(raw_frames).hexdigest(),
    }


def compare(a: dict, b: dict) -> dict:
    sa = a["samples"]
    sb = b["samples"]
    n = min(len(sa), len(sb))
    diffs = [sb[i] - sa[i] for i in range(n)]
    abs_diffs = [abs(v) for v in diffs]
    nonzero = sum(1 for v in abs_diffs if v != 0)
    max_abs = max(abs_diffs) if abs_diffs else 0
    rms = math.sqrt(sum(v * v for v in diffs) / n) if n else 0.0
    first_diff_indices = [i for i, v in enumerate(abs_diffs) if v != 0][:10]
    return {
        "same_params": a["params"] == b["params"],
        "same_pcm_sha256": a["sha256"] == b["sha256"],
        "compared_samples": n,
        "nonzero_diff_samples": nonzero,
        "max_abs_diff": max_abs,
        "rms_diff": rms,
        "first_diff_indices": first_diff_indices,
    }


def plot_compare(a: dict, b: dict, out_path: Path, window_ms: int) -> None:
    sr = a["params"]["framerate"]
    n = min(len(a["samples"]), len(b["samples"]), int(sr * window_ms / 1000))
    x = [i / sr * 1000 for i in range(n)]
    ya = [a["samples"][i] / 32768.0 for i in range(n)]
    yb = [b["samples"][i] / 32768.0 for i in range(n)]
    yd = [(b["samples"][i] - a["samples"][i]) / 32768.0 for i in range(n)]

    fig, axes = plt.subplots(3, 1, figsize=(14, 8), sharex=True)
    axes[0].plot(x, ya, linewidth=1.0)
    axes[0].set_title(a["path"].name)
    axes[1].plot(x, yb, linewidth=1.0)
    axes[1].set_title(b["path"].name)
    axes[2].plot(x, yd, linewidth=1.0, color="crimson")
    axes[2].set_title("Difference")
    axes[2].set_xlabel("Time (ms)")
    for ax in axes:
        ax.grid(True, alpha=0.3)
        ax.set_ylabel("amp")
    fig.tight_layout()
    fig.savefig(out_path, dpi=180)


def main() -> None:
    parser = argparse.ArgumentParser(description="Compare two 16-bit PCM WAV files.")
    parser.add_argument("reference", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--plot", type=Path, default=None, help="Optional output PNG path")
    parser.add_argument("--window-ms", type=int, default=200)
    args = parser.parse_args()

    ref = read_wav(args.reference)
    cand = read_wav(args.candidate)
    result = compare(ref, cand)

    print(f"REFERENCE: {ref['path']}")
    print(f"CANDIDATE: {cand['path']}")
    print(f"REFERENCE_PCM_SHA256: {ref['sha256']}")
    print(f"CANDIDATE_PCM_SHA256: {cand['sha256']}")
    for key in ["channels", "sampwidth", "framerate", "nframes", "comptype"]:
        print(f"REFERENCE_{key.upper()}: {ref['params'][key]}")
        print(f"CANDIDATE_{key.upper()}: {cand['params'][key]}")
    for key, value in result.items():
        print(f"{key.upper()}: {value}")

    if args.plot:
        plot_compare(ref, cand, args.plot, args.window_ms)
        print(f"PLOT: {args.plot}")


if __name__ == "__main__":
    main()
