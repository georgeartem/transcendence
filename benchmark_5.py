import os
import sys
import time
import resource
import multiprocessing

# ---------------------------------------------------------
# Initial sqrt(5) benchmarking script using three methods:
# 1. Newton-Raphson
# 2. Hemispheric Lattice Solver
# 3. 2(phi) - 1 = sqrt(5) derivation from Fibonacci

# ---------------------------------------------------------
# 1. Hardware & Memory Safety Guard (12GB Ceiling)
# ---------------------------------------------------------
MAX_RAM_BYTES = 12 * 1024 * 1024 * 1024  # 12 GB hard cap
DIGITS = 2_000_000                      # Target precision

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
# 3. Method B: Hemispheric Lattice Solver (1^2 + 2^2 = sqrt(5))
# ---------------------------------------------------------
def hemispheric_lattice_sqrt(digits: int) -> int:
    """
    Computes sqrt(5) anchored on the discrete triangle (2, 1 -> sqrt(5)).
    Uses inverse-root coupling (x_{k+1} = x_k * (3 - 5 * x_k^2) / 2)
    via pure BIGINT bit-shifts and multiplications (zero divisions in loop),
    then projects onto the 2/1 hypotenuse lattice.
    """
    # Work in binary fixed-point precision matching 10^digits
    # 1,000,000 decimal digits ≈ 3,321,928 bits (+ guard bits)
    bits = int(digits * 3.321928094887362) + 64
    
    # Anchor seed derived from the integer triangle legs: 2 / 5
    # (2 is used as the anchor leg; 2/5 ≈ 0.4 vs 1/sqrt(5) ≈ 0.44721)
    inv_sqrt = (2 << bits) // 5
    
    # Quadratic convergence using ONLY bit-shifts and BIGINT multiplies
    # Precision doubles each step; ~22 iterations reaches 1M digits
    three_shifted = 3 << (2 * bits)
    
    for step in range(25):
        check_memory_guard()
        # Square current inverse-root estimate
        sq = inv_sqrt * inv_sqrt
        # Compute residual term: (3 - 5 * x^2)
        term = three_shifted - 5 * sq
        # Shift back and multiply: x * term >> (2*bits + 1)
        inv_sqrt = (inv_sqrt * term) >> (2 * bits + 1)
        
    # Final projection: sqrt(5) = 5 * (1 / sqrt(5))
    # Convert from binary fixed-point (2^bits) to base-10 (10^digits)
    sqrt_binary = 5 * inv_sqrt
    return (sqrt_binary * (10 ** digits)) >> bits

# ---------------------------------------------------------
# 3. Method C: Fibonacci Derivation 2phi - 1 = sqrt(5)
# ---------------------------------------------------------
def fibonacci_derivation(digits: int) -> int:
    """
    Approximation for sqrt(5) via Fibonacci ratios using only big-integer
    arithmetic. Computes F_n, F_{n+1} to a depth sufficient for the requested
    digits, forms the fixed point vlaues of phi and 1/phi, adds them, then 
    converts the binary fixed-point result to a base-10 integer whose decimal
    representation is floor(sqrt(5) * 10^digits).
    """
    
    if digits < 1:
        raise ValueError("digits must be positive")

    # Digits of accuracy ≈ n * 2 * log10(φ) ≈ n * 0.417975
    # → n ≈ digits * 2.392  (+ small guard)
    fib_depth = int(digits * 2.392) + 16

    # Binary fixed-point width matching the decimal target (+ guard bits)
    bits = int(digits * 3.321928094887362) + 64

    # Classic Fibonacci recurrence, pure Python ints
    a, b = 0, 1                     # F_0, F_1
    for _ in range(fib_depth):
        a, b = b, a + b
    # now a = F_n, b = F_{n+1}
    if a == 0:
        raise ValueError("fib_depth too small")

    # Fixed-point phi = F_{n+1}/F_n   and   1/phi = F_n/F_{n+1}
    phi     = (b << bits) // a
    inv_phi = (a << bits) // b

    # sqrt(5) ≈ phi + 1/phi   (binary fixed-point)
    sqrt_binary = phi + inv_phi

    # Translate binary fixed-point → decimal integer
    # floor(sqrt(5) * 10^digits)
    return (sqrt_binary * (10 ** digits)) >> bits

# ---------------------------------------------------------
# 4. Benchmark Runner
# ---------------------------------------------------------
if __name__ == "__main__":
    print(f"=== Apple Silicon M2 Benchmark: sqrt(5) to {DIGITS:,} Digits ===")
    print(f"Memory Ceiling: 12.00 GB | Python: {sys.version.split()[0]}\n")

    # Run Classical
    print("[1/3] Running Classical BIGINT Newton-Raphson...")
    t0 = time.perf_counter()
    res_classical = classical_bigint_sqrt(5, DIGITS)
    t1 = time.perf_counter()
    time_classical = t1 - t0
    ram_after_classical = get_peak_ram_mb()
    print(f"      Time:     {time_classical:.4f} seconds")
    print(f"      Peak RAM: {ram_after_classical:.2f} MB\n")

    # Run Hemispheric Lattice
    print("[2/3] Running Hemispheric Lattice Solver (2^2+1^2=5)...")
    t2 = time.perf_counter()
    res_hemi = hemispheric_lattice_sqrt(DIGITS)
    t3 = time.perf_counter()
    time_hemi = t3 - t2
    ram_after_hemi = get_peak_ram_mb()
    print(f"      Time:     {time_hemi:.4f} seconds")
    print(f"      Peak RAM: {ram_after_hemi:.2f} MB\n")

    # Run Fibonacci Derivation
    print("[3/3] Running Fibonacci Derivation (2phi - 1)...")
    t4 = time.perf_counter()
    res_fib = fibonacci_derivation(DIGITS)
    t5 = time.perf_counter()
    time_fib = t5 - t4
    ram_after_fib = get_peak_ram_mb()
    print(f"      Time:     {time_fib:4f} seconds")
    print(f"      Peak RAM: {ram_after_fib} MB\n")
    
    # Verification
    sys.set_int_max_str_digits(DIGITS + 10)
    diff = abs(res_classical - res_hemi)
    speedup = time_classical / time_hemi if time_hemi > 0 else 0
    print("-" * 55)
    print(f"Exact Digit Match: {'YES (0 error)' if diff <= 1 else f'NO (diff={diff})'}")
    print(f"First 20 digits:   2.{str(res_hemi)[1:21]}...")
    print(f"Last 15 digits:    ...{str(res_hemi)[-15:]}")
    print(f"Speed Ratio:       {speedup:.2f}x (Hemispheric vs Classical)")

    diff_fib = abs(res_classical - res_fib)
    speedup_fib = time_classical / time_fib if time_fib > 0 else 0
    print("-" * 55)
    print(f"Exact Digit Match: {'YES (0 error}' if diff_fib <=1 else f'NO (diff_fib={diff_fib})'}")
    print(f"First 20 digits:   2.{str(res_fib)[1:21]}...")
    print(f"Last 15 digits:    ...{str(res_fib)[-15:]}")
    print(f"Speed Ratio: {speedup_fib:.2f}x (Classical vs Fibonacci)")
