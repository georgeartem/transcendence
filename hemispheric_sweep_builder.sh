clang -O3 -Wall -Wextra -pthread \
  -I/opt/homebrew/include -L/opt/homebrew/lib \
  hemispheric_benchmark137_v3.c -lgmp -lm -o hemispheric_benchmark137_v3

# Run sweep + full benchmark matching v3 defaults (1M digits, prime=17165, 1 worker, 4_10_1)
./hemispheric_benchmark137_v2 full 1000000 17165 1 4_10_1 sweep_17152_17168_c_v2.csv

# Add --power to enable sudo powermetrics CPU power sampling
./hemispheric_benchmark137_v2 sweep 50000 1 4_10_1 sweep_17152_17168_c_v2.csv --power
