import getpass
import csv
import re
import subprocess
import threading
import math
import sys
import time
import resource
import multiprocessing
from concurrent.futures import ProcessPoolExecutor

# ---------------------------------------------------------
# 0. Hardware & Memory Safety Guard (12GB Ceiling)
# ---------------------------------------------------------
MAX_RAM_BYTES = 12 * 1024 * 1024 * 1024  # 12 GB hard cap
DIGITS = 1_000_000                       # Target precision
PRIME_DIGITS = 20_245                     # Single-thread priming target (primed digit handoff)
SPLIT_MODE = "4_10_1"                       # Defines hemispheric decomposition (either 4_7 or 4_10_1)
NUM_WORKERS = 1                          # Configured CPU core count (4 or 8 threads)
BITS_PER_DIGIT = 3.321928094887362       # log2(10) 3.321928094887362 or log2(11) 3.459431618637297 or 2*log2(10) 6.643856189774725

def get_peak_ram_mb() -> float:
    usage = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    return usage / (1024 * 1024)

def check_memory_guard():
    usage = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    if usage > MAX_RAM_BYTES:
        raise MemoryError(f"Safety ceiling exceeded: {usage / (1024**3):.2f} GB > 12 GB")

# ---------------------------------------------------------
# 2. Sudo & CPU Powermetrics Sampler (Max / Avg mW)
# ---------------------------------------------------------
class CpuPowerMonitor:
    """
    Runs: sudo -S powermetrics -i 500 --samplers cpu_power | grep "CPU Power"
    during a benchmark window and tracks peak (max) and average CPU power in mW.
    """

    _POWER_RE = re.compile(r"CPU Power:\s*([0-9]+(?:\.[0-9]+)?)\s*(mW|W)\b", re.IGNORECASE)

    def __init__(self, sudo_password: str | None):
        self.sudo_password = sudo_password
        self._samples_mw: list[float] = []
        self._lock = threading.Lock()
        self._stop_event = threading.Event()
        self._reader_thread: threading.Thread | None = None
        self._pm_proc: subprocess.Popen | None = None
        self._grep_proc: subprocess.Popen | None = None

    def _parse_line_to_mw(self, line: str) -> float | None:
        match = self._POWER_RE.search(line)
        if not match:
            return None
        val = float(match.group(1))
        unit = match.group(2).lower()
        return val * 1000.0 if unit == "w" else val

    def _reader_loop(self):
        assert self._grep_proc is not None and self._grep_proc.stdout is not None
        try:
            for raw_line in self._grep_proc.stdout:
                if self._stop_event.is_set():
                    break
                line = raw_line.decode("utf-8", errors="ignore").strip()
                mw = self._parse_line_to_mw(line)
                if mw is not None:
                    with self._lock:
                        self._samples_mw.append(mw)
        except Exception:
            pass

    def start(self):
        with self._lock:
            self._samples_mw.clear()
        self._stop_event.clear()

        if not self.sudo_password:
            return

        try:
            pm_cmd = ["sudo", "-S", "-p", "", "powermetrics", "-i", "500", "--samplers", "cpu_power"]
            grep_cmd = ["grep", "--line-buffered", "CPU Power"]

            self._pm_proc = subprocess.Popen(
                pm_cmd,
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
            )
            self._grep_proc = subprocess.Popen(
                grep_cmd,
                stdin=self._pm_proc.stdout,
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
            )
            # Allow _pm_proc to receive SIGPIPE if _grep_proc exits
            if self._pm_proc.stdout is not None:
                self._pm_proc.stdout.close()

            if self._pm_proc.stdin is not None:
                self._pm_proc.stdin.write((self.sudo_password + "\n").encode("utf-8"))
                self._pm_proc.stdin.flush()
                self._pm_proc.stdin.close()

            self._reader_thread = threading.Thread(target=self._reader_loop, daemon=True)
            self._reader_thread.start()
        except Exception:
            self.stop()

    def stop(self) -> tuple[float | None, float | None, int]:
        self._stop_event.set()

        for proc in (self._grep_proc, self._pm_proc):
            if proc is not None and proc.poll() is None:
                try:
                    proc.terminate()
                except Exception:
                    pass

        if self._reader_thread is not None:
            self._reader_thread.join(timeout=1.5)

        for proc in (self._grep_proc, self._pm_proc):
            if proc is not None and proc.poll() is None:
                try:
                    proc.kill()
                    proc.wait(timeout=1.0)
                except Exception:
                    pass

        self._grep_proc = None
        self._pm_proc = None
        self._reader_thread = None

        with self._lock:
            samples = list(self._samples_mw)

        if not samples:
            return None, None, 0
        return max(samples), sum(samples) / len(samples), len(samples)


def prompt_and_validate_sudo() -> str | None:
    """
    Prompts for the user's sudo password so powermetrics can sample CPU power.
    Returns None if skipped or unavailable on non-macOS/unprivileged runs.
    """
    if sys.platform != "darwin":
        print("[!] Non-macOS platform detected; skipping sudo powermetrics CPU power sampling.\n")
        return None

    for attempt in range(3):
        pw = getpass.getpass("[sudo] Enter password to enable CPU powermetrics sampling (or Enter to skip): ")
        if not pw:
            print("[!] Skipping CPU powermetrics sampling.\n")
            return None

        check = subprocess.run(
            ["sudo", "-S", "-k", "-v"],
            input=(pw + "\n").encode("utf-8"),
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        if check.returncode == 0:
            print("[+] Sudo authenticated for CPU powermetrics.\n")
            return pw
        print(f"[!] Incorrect password (attempt {attempt + 1}/3).")

    print("[!] Continuing without live powermetrics CPU power readings.\n")
    return None


def format_power_metrics(max_mw: float | None, avg_mw: float | None, count: int) -> tuple[str, str]:
    if max_mw is None or avg_mw is None or count == 0:
        return "N/A", "N/A"
    return f"{max_mw:,.1f} mW (n={count})", f"{avg_mw:,.1f} mW (n={count})"

# ---------------------------------------------------------
# 3. Method A: Classical BIGINT Newton-Raphson (Division-Heavy)
# ---------------------------------------------------------
def classical_bigint_sqrt(n: int, digits: int) -> int:
    scale = 10 ** (2 * digits)
    scaled_n = n * scale
    x = 1 << ((scaled_n.bit_length() + 1) // 2)

    while True:
        check_memory_guard()
        x_next = (x + scaled_n // x) >> 1
        if x_next >= x:
            return x
        x = x_next

# ---------------------------------------------------------
# 4. Method B: Primed Hemispheric Lattice Solver
#    Preserves Top `prime_bits` Weights While Refining Lower Bits
# ---------------------------------------------------------
def prime_single_thread_inv_sqrt(target: int, prime_bits: int) -> int:
    """
    Single-threaded priming pass for 1/sqrt(target) in `prime_bits` fixed point.
    Produces the locked upper anchor for the first ~1,000 decimal digits.
    """
    check_memory_guard()
    inv_sqrt = (11 << prime_bits) // target
    three_bits = 3 << (2 * prime_bits)
    shift_back = 2 * prime_bits + 1

    for _ in range(14):
        sq_bits = inv_sqrt * inv_sqrt
        term_bits = three_bits - target * sq_bits
        next_inv_sqrt = (inv_sqrt * term_bits) >> shift_back
        if next_inv_sqrt == inv_sqrt:
            break
        inv_sqrt = next_inv_sqrt

    return inv_sqrt

def compute_component_step(
    component_value,
    current_inv_sqrt_bits: int,
    primed_upper_bits: int,
    lower_bits: int,
    modulus_or_target: int,
    full_bits: int,
) -> int:
    """
    Computes a branch update in the lower bit-band without overwriting
    `primed_upper_bits`. Branch weights are scaled into `lower_bits` (or
    applied as a low-bit residual) so the top `prime_bits` stay intact.
    """
    check_memory_guard()
    weight = sum(component_value) if isinstance(component_value, (tuple, list)) else component_value

    if lower_bits > 0:
        low_injection = ((weight << lower_bits) // modulus_or_target) >> 2
        lower_mask = (1 << lower_bits) - 1
        current_lower = current_inv_sqrt_bits & lower_mask
        active_lower = (current_lower + low_injection) & lower_mask
        active = primed_upper_bits + active_lower
    else:
        active = primed_upper_bits

    three_bits = 3 << (2 * full_bits)
    shift_back = 2 * full_bits + 1

    sq_bits = active * active
    term_bits = three_bits - modulus_or_target * sq_bits
    updated = (active * term_bits) >> shift_back

    if lower_bits > 0:
        lower_mask = (1 << lower_bits) - 1
        return primed_upper_bits + (updated & lower_mask)
    return primed_upper_bits

def combine_hemispheric_branches(
    *branch_parts_bits: int,
    primed_upper_bits: int,
    lower_bits: int,
    normalize: bool = True,
) -> int:
    """
    Combines branch outputs while preserving `primed_upper_bits` intact.
    Averages only the lower-band refinements so the primed anchor is never overwritten.
    """
    check_memory_guard()
    if lower_bits <= 0 or len(branch_parts_bits) == 0:
        return primed_upper_bits

    lower_mask = (1 << lower_bits) - 1
    lower_parts = [part & lower_mask for part in branch_parts_bits]
    total_lower = sum(lower_parts)
    combined_lower = (total_lower // len(lower_parts)) if normalize else total_lower
    return primed_upper_bits + (combined_lower & lower_mask)

def hemispheric_lattice_sqrt(
    digits: int,
    prime_digits: int = PRIME_DIGITS,
    max_workers: int = NUM_WORKERS,
    split_mode: str = SPLIT_MODE,
    steps: int | None = None,
) -> int:
    """
    1. Computes the first `prime_digits` (~1,000) in a single thread.
    2. Locks those bits in the upper `prime_bits` band (`primed_upper_bits`).
    3. Runs branch split/recombine on the lower bits from digit `prime_digits + 1` onward.
    """
    target = 131
    full_bits = int(digits * BITS_PER_DIGIT) + 64
    effective_prime_digits = min(prime_digits, digits)
    prime_bits = int(effective_prime_digits * BITS_PER_DIGIT) + 64
    lower_bits = max(0, full_bits - prime_bits)

    primed_inv_sqrt = prime_single_thread_inv_sqrt(target, prime_bits)
    primed_upper_bits = primed_inv_sqrt << lower_bits
    combined_inv_sqrt = primed_upper_bits

    if steps is None:
        if lower_bits > 0 and prime_bits > 0:
            steps = max(1, math.ceil(math.log2(full_bits / prime_bits)) + 2)
        else:
            steps = 0

    if split_mode == "4_10_1":
        components = [4, (2, 5), 1]
    else:
        components = [4, (4, 7)]

    if steps > 0 and lower_bits > 0:
        with ProcessPoolExecutor(max_workers=max_workers) as branch_executor:
            for _ in range(steps):
                check_memory_guard()
                futures = [
                    branch_executor.submit(
                        compute_component_step,
                        comp,
                        combined_inv_sqrt,
                        primed_upper_bits,
                        lower_bits,
                        target,
                        full_bits,
                    )
                    for comp in components
                ]
                step_parts = [fut.result() for fut in futures]
                combined_inv_sqrt = combine_hemispheric_branches(
                    *step_parts,
                    primed_upper_bits=primed_upper_bits,
                    lower_bits=lower_bits,
                    normalize=True,
                )

    sqrt_binary = target * combined_inv_sqrt
    return (sqrt_binary * (10 ** digits)) >> full_bits

# Function for sweeping PRIME_DIGITS from 17,152 to 17,168 at 50,000 target digits
def run_prime_sweep_17152_17168(
    sweep_digits: int = 50_000,
    max_workers: int = NUM_WORKERS,
    split_mode: str = SPLIT_MODE,
    csv_path: str = "131_sweep_20237_20245.csv",
):
    target = 131
    full_bits = int(sweep_digits * BITS_PER_DIGIT) + 64
    components = [4, (2, 5), 1] if split_mode == "4_10_1" else [4, (4, 7)]
    max_weight = max(
        sum(comp) if isinstance(comp, (tuple, list)) else comp
        for comp in components
    )

    sys.set_int_max_str_digits(sweep_digits + 20)
    t_ref = time.perf_counter()
    res_ref = classical_bigint_sqrt(target, sweep_digits)
    s_ref = str(res_ref)
    print(f"[Ref] Computed {sweep_digits:,} digits of sqrt({target}) in {time.perf_counter() - t_ref:.3f}s")

    fieldnames = [
        "prime_digits",
        "prime_bits",
        "lower_bits",
        "max_low_injection_bits",
        "first_mismatch_decimal",
        "doubling_ratio",
        "hemi_time_sec",
        "peak_ram_mb",
    ]

    with open(csv_path, "w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=fieldnames)
        writer.writeheader()

        for p_digits in range(20_237, 20_245):
            prime_bits = int(p_digits * BITS_PER_DIGIT) + 64
            lower_bits = max(0, full_bits - prime_bits)
            max_low_inj = (((max_weight << lower_bits) // target) >> 2) if lower_bits > 0 else 0
            max_low_inj_bits = max_low_inj.bit_length()

            t0 = time.perf_counter()
            res_h = hemispheric_lattice_sqrt(
                sweep_digits,
                prime_digits=p_digits,
                max_workers=max_workers,
                split_mode=split_mode,
            )
            dt = time.perf_counter() - t0

            s_h = str(res_h)
            first_idx = next(
                (i for i, (a, b) in enumerate(zip(s_ref, s_h)) if a != b),
                min(len(s_ref), len(s_h)),
            )
            first_decimal = max(0, first_idx - 2)
            ratio = first_decimal / p_digits if p_digits > 0 else 0.0

            row = {
                "prime_digits": p_digits,
                "prime_bits": prime_bits,
                "lower_bits": lower_bits,
                "max_low_injection_bits": max_low_inj_bits,
                "first_mismatch_decimal": first_decimal,
                "doubling_ratio": round(ratio, 4),
                "hemi_time_sec": round(dt, 4),
                "peak_ram_mb": round(get_peak_ram_mb(), 2),
            }
            writer.writerow(row)
            f.flush()
            print(
                f"prime_digits={p_digits} | prime_bits={prime_bits} | "
                f"mismatch_dec={first_decimal:,} ({ratio:.3f}x) | time={dt:.3f}s"
            )

    print(f"[+] Saved sweep results to {csv_path}")

# ---------------------------------------------------------
# 5. Benchmark Runner
# ---------------------------------------------------------
if __name__ == "__main__":
    multiprocessing.set_start_method("spawn", force=True)

# Sweep PRIME_DIGITS from 17,152 to 17,168 at 50,000 target digits
    run_prime_sweep_17163_17168(
        sweep_digits=50_000,
        max_workers=NUM_WORKERS,
        split_mode=SPLIT_MODE,
        csv_path="131_sweep_17163_17168.csv",
    )

    print(f"=== Primed Hemispheric Benchmark: sqrt(131) to {DIGITS:,} Digits ===")
    print(f"Locked Prime Band: first {PRIME_DIGITS:,} digits (1 thread) | Workers: {NUM_WORKERS}\n")

    sudo_pw = prompt_and_validate_sudo()
    power_monitor = CpuPowerMonitor(sudo_pw)
    power_monitor.start()

    t0 = time.perf_counter()
    with ProcessPoolExecutor(max_workers=NUM_WORKERS) as executor:
        res_classical = executor.submit(classical_bigint_sqrt, 131, DIGITS).result()
    time_classical = time.perf_counter() - t0
    max_mw_classical, avg_mw_classical, n_classical = power_monitor.stop()
    max_p_class_str, avg_p_class_str = format_power_metrics(max_mw_classical, avg_mw_classical, n_classical)
    print(f"[1/2] Classical Newton-Raphson: {time_classical:.4f}s | Peak RAM: {get_peak_ram_mb():.2f} MB")
    print(f"      Peak CPU Power: {max_p_class_str}")
    print(f"      Avg CPU Power:  {avg_p_class_str}\n")

    t2 = time.perf_counter()
    power_monitor.start()
    res_hemi = hemispheric_lattice_sqrt(DIGITS, prime_digits=PRIME_DIGITS, split_mode=SPLIT_MODE, max_workers=NUM_WORKERS)
    time_hemi = time.perf_counter() - t2
    max_mw_hemi, avg_mw_hemi, n_hemi = power_monitor.stop()
    max_p_hemi_str, avg_p_hemi_str = format_power_metrics(max_mw_hemi, avg_mw_hemi, n_hemi)
    print(f"[2/2] Primed Hemispheric Solver: {time_hemi:.4f}s | Peak RAM: {get_peak_ram_mb():.2f} MB\n")
    print(f"      Peak CPU Power: {max_p_hemi_str}")
    print(f"      Avg CPU Power:  {avg_p_hemi_str}\n")

    # Verification & Metrics
    sys.set_int_max_str_digits(DIGITS + 10)
    diff = abs(res_classical - res_hemi)
    speedup = time_classical / time_hemi if time_hemi > 0 else 0
    print("-" * 55)
    print(f"Exact Digit Match: {'YES (0 error)' if diff <= 1 else f'NO...'}")
    if diff > 1:
        s_class, s_hemi = str(res_classical), str(res_hemi)
        first_mismatch = next(
            (i for i, (a, b) in enumerate(zip(s_class, s_hemi)) if a != b),
            min(len(s_class), len(s_hemi)),
        )
        print(
            f"      First digit mismatch at index {first_mismatch} "
            f"(of {len(s_class)} total digits; {max(0, first_mismatch - 2)} decimal places deep)"
        )
    print(f"First 20 digits:   11.{str(res_hemi)[2:22]}...")
    print(f"Last 15 digits:    ...{str(res_hemi)[-15:]}")
    print(f"Speed Ratio:       {speedup:.2f}x (Hemispheric vs Classical)")
