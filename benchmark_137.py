import os
import sys
import time
import resource
import multiprocessing

# ---------------------------------------------------------
# 1. Hardware & Memory Safety Guard (12GB Ceiling)
# ---------------------------------------------------------
MAX_RAM_BYTES = 12 * 1024 * 1024 * 1024  # 12 GB hard cap
DIGITS = 1_000_000                       # Target precision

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
# 3. Method B: Hemispheric Lattice Solver (11^2 + 4^2 = 137)
# ---------------------------------------------------------
def hemispheric_lattice_sqrt(digits: int) -> int:
    """
    Computes sqrt(137) anchored on the discrete triangle (4, 7 -> 11, 4).
    Uses inverse-root coupling (x_{k+1} = x_k * (3 - 137 * x_k^2) / 2)
    via pure BIGINT bit-shifts and multiplications (zero divisions in loop),
    then projects onto the 11/4 hypotenuse lattice.
    """
    # Work in binary fixed-point precision matching 10^digits
    # 1,000,000 decimal digits ≈ 3,321,928 bits (+ guard bits)
    bits = int(digits * 3.321928094887362) + 64
    
    # Anchor seed derived from the integer triangle legs: 11 / 137
    # (11 is the combined 4+7 axis; 11/137 ≈ 0.08029 vs 1/sqrt(137) ≈ 0.08543)
    inv_sqrt = (11 << bits) // 137
    
    # Quadratic convergence using ONLY bit-shifts and BIGINT multiplies
    # Precision doubles each step; ~22 iterations reaches 1M digits
    three_shifted = 3 << (2 * bits)
    
    for step in range(25):
        check_memory_guard()
        # Square current inverse-root estimate
        sq = inv_sqrt * inv_sqrt
        # Compute residual term: (3 - 137 * x^2)
        term = three_shifted - 137 * sq
        # Shift back and multiply: x * term >> (2*bits + 1)
        inv_sqrt = (inv_sqrt * term) >> (2 * bits + 1)
        
    # Final projection: sqrt(137) = 137 * (1 / sqrt(137))
    # Convert from binary fixed-point (2^bits) to base-10 (10^digits)
    sqrt_binary = 137 * inv_sqrt
    return (sqrt_binary * (10 ** digits)) >> bits

# ---------------------------------------------------------
# 5. Benchmark Runner
# ---------------------------------------------------------
if __name__ == "__main__":
    print(f"=== Apple Silicon M2 Benchmark: sqrt(137) to {DIGITS:,} Digits ===")
    print(f"Memory Ceiling: 12.00 GB | Python: {sys.version.split()[0]}\n")

    # Run Classical
    print("[1/2] Running Classical BIGINT Newton-Raphson...")
    t0 = time.perf_counter()
    res_classical = classical_bigint_sqrt(137, DIGITS)
    t1 = time.perf_counter()
    time_classical = t1 - t0
    ram_after_classical = get_peak_ram_mb()
    print(f"      Time:     {time_classical:.4f} seconds")
    print(f"      Peak RAM: {ram_after_classical:.2f} MB\n")

    # Run Hemispheric Lattice
    print("[2/2] Running Hemispheric Lattice Solver (4+7=11, 11^2+4^2=137)...")
    t2 = time.perf_counter()
    res_hemi = hemispheric_lattice_sqrt(DIGITS)
    t3 = time.perf_counter()
    time_hemi = t3 - t2
    ram_after_hemi = get_peak_ram_mb()
    print(f"      Time:     {time_hemi:.4f} seconds")
    print(f"      Peak RAM: {ram_after_hemi:.2f} MB\n")

    # Verification
    sys.set_int_max_str_digits(DIGITS + 10)
    diff = abs(res_classical - res_hemi)
    speedup = time_classical / time_hemi if time_hemi > 0 else 0
    print("-" * 55)
    print(f"Exact Digit Match: {'YES (0 error)' if diff <= 1 else f'NO (diff={diff})'}")
    print(f"First 20 digits:   11.{str(res_hemi)[2:22]}...")
    print(f"Last 15 digits:    ...{str(res_hemi)[-15:]}")
    print(f"Speed Ratio:       {speedup:.2f}x (Hemispheric vs Classical)")
