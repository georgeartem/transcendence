import math
import os
import sys
import time
import resource
import multiprocessing
from concurrent.futures import ProcessPoolExecutor

# ---------------------------------------------------------
# 1. Hardware & Memory Safety Guard (12GB Ceiling)
# ---------------------------------------------------------
MAX_RAM_BYTES = 12 * 1024 * 1024 * 1024  # 12 GB hard cap
DIGITS = 2_000_000                       # Target precision
PRIME_DIGITS = 1_000_000                     # Single-thread priming target (digit at which to handoff)
NUM_WORKERS = 4                          # Configured CPU core count (4 or 8 threads)
BITS_PER_DIGIT = 3.321928094887362       # log2(10)

def get_peak_ram_mb() -> float:
    # macOS ru_maxrss is reported in bytes
    usage = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    return usage / (1024 * 1024)

def check_memory_guard():
    usage = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    if usage > MAX_RAM_BYTES:
        raise MemoryError(f"Safety ceiling exceeded: {usage / (1024**3):.2f} GB > 12 GB")

# ---------------------------------------------------------
# 2. Method A: Classical BIGINT Newton-Raphson (Division-Heavy)
# ---------------------------------------------------------
def classical_bigint_sqrt(n: int, digits: int) -> int:
    """
    Computes floor(sqrt(n) * 10^digits) using pure BIGINT Newton-Raphson.
    Requires full-width integer division at every step.
    """
    scale = 10 ** (2 * digits)
    scaled_n = n * scale

    # Initial guess based on bit length
    x = 1 << ((scaled_n.bit_length() + 1) // 2)

    while True:
        check_memory_guard()
        # Classic Babylonian step: x = (x + S // x) // 2
        x_next = (x + scaled_n // x) >> 1
        if x_next >= x:
            return x
        x = x_next

# ---------------------------------------------------------
# 3. Method B: Primed Hemispheric Lattice Solver (11^2 + 4^2 = 137)
#    Single-Thread 1,000-Digit Prime -> Per-Step Split & Recombine
# ---------------------------------------------------------
def prime_single_thread_inv_sqrt(target: int, prime_bits: int) -> int:
    """
    Single-threaded priming pass for 1/sqrt(target) in `prime_bits` fixed point
    (covering the first ~100,000 decimal digits before multi-branch handoff).
    """
    check_memory_guard()
    # Initial inverse-root approximation scaled by 2^prime_bits
    inv_sqrt = (11 << prime_bits) // target
    three_bits = 3 << (2 * prime_bits)
    shift_back = 2 * prime_bits + 1

    # ~12 iterations of x * (3 - target * x^2) / 2 easily saturates ~3,386 bits
    for _ in range(14):
        sq_bits = inv_sqrt * inv_sqrt
        term_bits = three_bits - target * sq_bits
        next_inv_sqrt = (inv_sqrt * term_bits) >> shift_back
        if next_inv_sqrt == inv_sqrt:
            break
        inv_sqrt = next_inv_sqrt

    # Final projection: sqrt(137) = 137 * (1 / sqrt(137))
    # Convert from binary fixed-point (2^bits) to base-10 (10^digits)
    # sqrt_binary = 137 * inv_sqrt
    return inv_sqrt
    #(sqrt_binary * (10 ** digits)) >> bits
    
def compute_component_step(component_value, inv_sqrt_bits: int, modulus_or_target: int, bits: int) -> int:
    """
    Computes a single inverse-root sub-step for a branch component in binary fixed point.
    """
    check_memory_guard()
    weight = sum(component_value) if isinstance(component_value, (tuple, list)) else component_value

    # Blend branch weight into the active fixed-point state for this step
    active = inv_sqrt_bits + ((weight << bits) // modulus_or_target) >> 1
    three_bits = 3 << (2 * bits)
    shift_back = 2 * bits + 1

    sq_bits = active * active
    term_bits = three_bits - modulus_or_target * sq_bits
    return (active * term_bits) >> shift_back

def combine_hemispheric_branches(*branch_parts_bits: int, normalize: bool = True) -> int:
    """
    Combines branch outputs at each step (or at final projection).
    When normalize=True, averages the branches so the combined inverse-root
    stays near 1/sqrt(137) rather than scaling up by the number of branches.
    """
    check_memory_guard()
    total = sum(branch_parts_bits)
    if normalize and len(branch_parts_bits) > 0:
        return total // len(branch_parts_bits)
    return total

def hemispheric_lattice_sqrt(
    digits: int,
    prime_digits: int = PRIME_DIGITS,
    max_workers: int = NUM_WORKERS,
    split_mode: str = "4_10_1",
    steps: int | None = None,
) -> int:
    """
    1. Computes the first `prime_digits` (default 1,000) in a single thread.
    2. Hands off the aligned fixed-point state at the `prime_digits + 1` boundary.
    3. Refines the remaining digits via per-step branch splitting and recombination,
       projecting to base-10 scaled digits at the very end.
    """
    target = 137
    full_bits = int(digits * BITS_PER_DIGIT) + 64
    effective_prime_digits = min(prime_digits, digits)
    prime_bits = int(effective_prime_digits * BITS_PER_DIGIT) + 64

    # Step 1: Single-thread prime for the first ~1,000 digits
    primed_inv_sqrt = prime_single_thread_inv_sqrt(target, prime_bits)

    # Step 2: Hand off aligned state at full_bits for the 1001st digit onward
    if full_bits >= prime_bits:
        combined_inv_sqrt = primed_inv_sqrt << (full_bits - prime_bits)
    else:
        combined_inv_sqrt = primed_inv_sqrt >> (prime_bits - full_bits)

    # Doubling steps needed from prime_bits up to full_bits (+2 margin)
    if steps is None:
        if full_bits > prime_bits:
            steps = max(1, math.ceil(math.log2(full_bits / prime_bits)) + 2)
        else:
            steps = 0

    if split_mode == "4_10_1":
        components = [4, (2, 5), 1]
    else:
        components = [4, (4, 7)]

    # Step 3: Per-step branch split & recombination for remaining digits
    if steps > 0:
        with ProcessPoolExecutor(max_workers=max_workers) as branch_executor:
            for _ in range(steps):
                check_memory_guard()
                futures = [
                    branch_executor.submit(compute_component_step, comp, combined_inv_sqrt, target, full_bits)
                    for comp in components
                ]
                step_parts = [fut.result() for fut in futures]
                combined_inv_sqrt = combine_hemispheric_branches(*step_parts, normalize=True)

    # Single final projection into base-10 scaled digits
    sqrt_binary = target * combined_inv_sqrt
    return (sqrt_binary * (10 ** digits)) >> full_bits

# ---------------------------------------------------------
# 4. Multi-Core Worker Wrappers for Sequential Execution
# ---------------------------------------------------------
def run_classical_worker(n, digits):
    print("[-] [Worker-Classical] Initializing multi-core Newton-Raphson runner...")
    return classical_bigint_sqrt(n, digits)

def run_hemi_worker(digits, prime_digits=PRIME_DIGITS, max_workers=NUM_WORKERS, split_mode="4_10_1", steps=None):
    print(f"[-] [Worker-Hemi] Priming first {prime_digits:,} digits (1 thread) -> splitting from digit {prime_digits + 1:,} ({split_mode})...")
    return hemispheric_lattice_sqrt(
        digits,
        prime_digits=prime_digits,
        max_workers=max_workers,
        split_mode=split_mode,
        steps=steps,
    )

# ---------------------------------------------------------
# 5. Benchmark Runner with Core Allocation
# ---------------------------------------------------------
if __name__ == "__main__":
    # Ensure safe multiprocessing start method for macOS Apple Silicon
    multiprocessing.set_start_method("spawn", force=True)

    print(f"=== Apple Silicon M2 Multi-Core Benchmark: sqrt(137) to {DIGITS:,} Digits ===")
    print(f"Prime Boundary: {PRIME_DIGITS:,} digits (1 thread) -> Split from digit {PRIME_DIGITS + 1:,}")
    print(f"Memory Ceiling: 12.00 GB | Allocated Cores: {NUM_WORKERS} | Python: {sys.version.split()[0]}\n")

    # Run Classical Sequentially using ProcessPoolExecutor to engage core pool
    print("[1/2] Running Classical BIGINT Newton-Raphson across core pool...")
    t0 = time.perf_counter()
    with ProcessPoolExecutor(max_workers=NUM_WORKERS) as executor:
        future_classical = executor.submit(run_classical_worker, 137, DIGITS)
        res_classical = future_classical.result()
    t1 = time.perf_counter()
    time_classical = t1 - t0
    ram_after_classical = get_peak_ram_mb()
    print(f"      Time:     {time_classical:.4f} seconds")
    print(f"      Peak RAM: {ram_after_classical:.2f} MB\n")

    # Run Hemispheric Lattice with 1,000-digit single-thread prime + per-step split/recombine
    print("[2/2] Running Primed Hemispheric Lattice Solver...")
    t2 = time.perf_counter()
    res_hemi = run_hemi_worker(
        DIGITS,
        prime_digits=PRIME_DIGITS,
        max_workers=NUM_WORKERS,
        split_mode="4_10_1",
    )
    t3 = time.perf_counter()
    time_hemi = t3 - t2
    ram_after_hemi = get_peak_ram_mb()
    print(f"      Time:     {time_hemi:.4f} seconds")
    print(f"      Peak RAM: {ram_after_hemi:.2f} MB\n")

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
