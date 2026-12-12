"""Measure a live 5.8 GHz analog VTX with the Pluto: level, line/field rate,
sync/burst profile. RX only. FFT autocorrelation keeps the capture tractable.
"""
import ctypes.util
import os
import time

import numpy as np

def _find_libiio_dir():
    """Directory containing libiio.dll, from LIBIIO_DIR or PATH. No user paths."""
    explicit = os.environ.get("LIBIIO_DIR")
    if explicit and os.path.isfile(os.path.join(explicit, "libiio.dll")):
        return explicit
    for part in os.environ.get("PATH", "").split(os.pathsep):
        if part and os.path.isfile(os.path.join(part, "libiio.dll")):
            return part
    return None


DLL_DIR = _find_libiio_dir()
if DLL_DIR:
    if hasattr(os, "add_dll_directory"):
        os.add_dll_directory(DLL_DIR)
    os.environ["PATH"] = DLL_DIR + os.pathsep + os.environ.get("PATH", "")
    _orig = ctypes.util.find_library
    ctypes.util.find_library = lambda n: (
        os.path.join(DLL_DIR, "libiio.dll") if "iio" in n.lower() else _orig(n)
    )
try:
    import iio  # noqa: E402
except ImportError as exc:
    raise SystemExit(
        "libiio Python bindings not found; install iio.py and libiio, or set "
        "LIBIIO_DIR to the directory containing libiio.dll"
    ) from exc

FREQ_HZ = 5917e6
FS = 30.72e6
N = 1 << 21
GAIN_DB = 60

ctx = iio.Context("usb:")
phy = ctx.find_device("ad9361-phy")
phy.find_channel("altvoltage0", True).attrs["frequency"].value = str(int(FREQ_HZ))
rx = phy.find_channel("voltage0", False)
rx.attrs["gain_control_mode"].value = "manual"
rx.attrs["hardwaregain"].value = str(GAIN_DB)
rx.attrs["sampling_frequency"].value = str(int(FS))
rx.attrs["rf_bandwidth"].value = str(int(FS))
rx.attrs["rf_port_select"].value = "A_BALANCED"
cf = ctx.find_device("cf-ad9361-lpc")
for ch in cf.channels:
    ch.enabled = ch.id in ("voltage0", "voltage1")
buf = iio.Buffer(cf, N, False)
time.sleep(0.1)
buf.refill()
x = np.frombuffer(bytes(buf.read()), dtype="<i2").astype(np.float32)
m = x.size // 2
z = x[0 : 2 * m : 2] + 1j * x[1 : 2 * m : 2]
amp = np.abs(z)
print(f"LO {FREQ_HZ / 1e6:.1f} MHz gain {GAIN_DB} dB  amp mean={amp.mean():.1f} "
      f"p99={np.percentile(amp, 99):.1f} max={amp.max():.1f}", flush=True)

# FM discriminator, then FFT autocorrelation (the old direct np.correlate on
# multi-megasample captures effectively never finished).
fm = np.angle(z[1:] * np.conj(z[:-1])).astype(np.float32)
v = fm - fm.mean()
nfft = 1 << int(np.ceil(np.log2(2 * len(v))))
spec = np.fft.rfft(v, nfft)
ac = np.fft.irfft(spec * np.conj(spec))[: len(v)]
ac /= ac[0]
lo, hi = int(FS / 20000), int(FS / 12000)
lag = lo + int(np.argmax(ac[lo:hi]))
print(f"line period {lag / FS * 1e6:.3f} us = {FS / lag:.2f} Hz "
      f"(corr {ac[lag]:.3f}); PAL 64.000us/15625Hz, NTSC 63.556us/15734Hz",
      flush=True)

# Field rate from block energy, 100 us blocks.
blk = int(FS * 100e-6)
nb = len(fm) // blk
e = np.sqrt(np.mean(fm[: nb * blk].reshape(nb, blk) ** 2, axis=1))
e -= e.mean()
ef = np.fft.rfft(e, 1 << int(np.ceil(np.log2(2 * nb))))
ea = np.fft.irfft(ef * np.conj(ef))[:nb]
ea /= ea[0]
l0, l1 = int(0.012 / 100e-6), int(0.024 / 100e-6)
field_lag = l0 + int(np.argmax(ea[l0:l1]))
print(f"field period ~{field_lag * 100:.1f} us = {1 / (field_lag * 100e-6):.2f} Hz "
      f"(corr {ea[field_lag]:.3f}); PAL 20000us, NTSC 16683us", flush=True)

# Fold one line and report the phase structure. A real VTX must show a deep,
# narrow h-sync and defined back porch; noise has no coherent minimum.
idx = np.arange(0, len(fm) - lag, lag)
lines = np.stack([fm[i : i + lag] for i in idx[: min(len(idx), 1000)]])
prof = np.median(lines, axis=0)
p = (prof - prof.min()) / (prof.max() - prof.min() + 1e-9)
print("folded profile (us:level): " +
      " ".join(f"{us}:{p[int(us * FS / 1e6)]:.2f}" for us in range(0, 63, 2)), flush=True)
for name, a, b in (("sync 0-4.5", 0, 4.5), ("burst 5.7-7.8", 5.7, 7.8),
                   ("backporch 8-10.5", 8, 10.5), ("active 11-60", 11, 60)):
    print(f"  {name:16s} {p[int(a * FS / 1e6):int(b * FS / 1e6)].mean():.3f}", flush=True)
