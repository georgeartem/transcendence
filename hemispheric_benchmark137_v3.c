/*
 * hemispheric_benchmark137_v2.c
 *
 * C rewrite of multithreading_hemi_benchmark137_v3.py and the PRIME_DIGITS
 * (17,152..17,168) sweep using GMP (mpz_t), POSIX threads (pthread), CPU time
 * & core utilization tracking (CLOCK_THREAD_CPUTIME_ID / getrusage), and live
 * macOS powermetrics CPU power sampling (via sudo/powermetrics).
 *
 * Build (Apple Silicon + Homebrew GMP):
 *   clang -O3 -Wall -Wextra -pthread \
 *     -I/opt/homebrew/include -L/opt/homebrew/lib \
 *     hemispheric_benchmark137_v2.c -lgmp -lm -o hemispheric_benchmark137_v2
 *
 * Usage:
 *   ./hemispheric_benchmark137_v2 sweep [sweep_digits] [num_workers] [split_mode] [csv_path] [--power]
 *   ./hemispheric_benchmark137_v2 bench [target_digits] [prime_digits] [num_workers] [split_mode] [--power]
 *   ./hemispheric_benchmark137_v2 full  [target_digits] [prime_digits] [num_workers] [split_mode] [csv_path] [--power]
 */

#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__) && defined(__MACH__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <gmp.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#ifndef TARGET_VALUE
#define TARGET_VALUE 137UL
#endif

#ifndef MAX_RAM_BYTES
#define MAX_RAM_BYTES (12ULL * 1024ULL * 1024ULL * 1024ULL)
#endif

#ifndef DEFAULT_DIGITS
#define DEFAULT_DIGITS 1000000L
#endif

#ifndef DEFAULT_SWEEP_DIGITS
#define DEFAULT_SWEEP_DIGITS 50000L
#endif

#ifndef DEFAULT_PRIME_DIGITS
#define DEFAULT_PRIME_DIGITS 17165L
#endif

#ifndef DEFAULT_NUM_WORKERS
#define DEFAULT_NUM_WORKERS 1
#endif

#ifndef DEFAULT_BITS_PER_DIGIT
#define DEFAULT_BITS_PER_DIGIT 3.321928094887362
#endif

typedef enum {
    SPLIT_4_4_7 = 0,
    SPLIT_4_10_1 = 1
} split_mode_t;

typedef struct {
    int weight;
    unsigned long target;
    mp_bitcnt_t full_bits;
    mp_bitcnt_t prime_bits;
    mp_bitcnt_t lower_bits;
    int steps;
    mpz_t *current_inv_sqrt;
    mpz_t *primed_upper;
    mpz_t *out_part;
    double worker_cpu_sec;
    int status;
} branch_worker_arg_t;

typedef struct {
    int enabled;
    char sudo_pw[256];
    pid_t pm_pid;
    pid_t grep_pid;
    int pipe_fd;
    pthread_t reader_tid;
    pthread_mutex_t lock;
    volatile int stop_flag;
    double *samples_mw;
    size_t sample_count;
    size_t sample_cap;
    double max_mw;
    double sum_mw;
} cpu_power_monitor_t;

typedef struct {
    double wall_sec;
    double user_cpu_sec;
    double sys_cpu_sec;
    double total_cpu_sec;
    double avg_core_util;     /* total_cpu_sec / wall_sec */
    double peak_ram_mb;
    double max_cpu_mw;
    double avg_cpu_mw;
    size_t power_samples;
} run_telemetry_t;

static double now_monotonic_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static double now_thread_cpu_sec(void) {
#if defined(CLOCK_THREAD_CPUTIME_ID)
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0) {
        return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
    }
#endif
    return 0.0;
}

static double timeval_to_sec(const struct timeval *tv) {
    return (double)tv->tv_sec + (double)tv->tv_usec * 1e-6;
}

static uint64_t get_peak_ram_bytes(void) {
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0) {
        return 0ULL;
    }
#if defined(__APPLE__) && defined(__MACH__)
    return (uint64_t)ru.ru_maxrss;
#else
    return (uint64_t)ru.ru_maxrss * 1024ULL;
#endif
}

static double get_peak_ram_mb(void) {
    return (double)get_peak_ram_bytes() / (1024.0 * 1024.0);
}

static int check_memory_guard(void) {
    uint64_t bytes = get_peak_ram_bytes();
    if (bytes > MAX_RAM_BYTES) {
        fprintf(stderr, "[!] Memory safety ceiling exceeded: %.2f GB > 12.00 GB\n",
                (double)bytes / (1024.0 * 1024.0 * 1024.0));
        return -1;
    }
    return 0;
}

static void read_process_cpu_times(double *out_user_sec, double *out_sys_sec) {
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        if (out_user_sec) *out_user_sec = timeval_to_sec(&ru.ru_utime);
        if (out_sys_sec) *out_sys_sec = timeval_to_sec(&ru.ru_stime);
    } else {
        if (out_user_sec) *out_user_sec = 0.0;
        if (out_sys_sec) *out_sys_sec = 0.0;
    }
}

static long get_logical_cpu_count(void) {
#if defined(_SC_NPROCESSORS_ONLN)
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n > 0) return n;
#endif
    return 1L;
}

/* ---------------------------------------------------------
 * CPU Powermetrics Sampler (macOS sudo powermetrics -i 500)
 * --------------------------------------------------------- */
static double parse_cpu_power_mw_line(const char *line, int *ok) {
    *ok = 0;
    const char *p = strstr(line, "CPU Power:");
    if (!p) {
        return 0.0;
    }
    p += strlen("CPU Power:");
    while (*p == ' ' || *p == '\t') p++;

    char *endptr = NULL;
    double val = strtod(p, &endptr);
    if (endptr == p) {
        return 0.0;
    }
    while (*endptr == ' ' || *endptr == '\t') endptr++;

    if (strncmp(endptr, "mW", 2) == 0 || strncmp(endptr, "mw", 2) == 0) {
        *ok = 1;
        return val;
    }
    if ((endptr[0] == 'W' || endptr[0] == 'w') &&
        (endptr[1] == '\0' || endptr[1] == ' ' || endptr[1] == '\n' || endptr[1] == '\r')) {
        *ok = 1;
        return val * 1000.0;
    }
    return 0.0;
}

static void *power_reader_thread_fn(void *arg) {
    cpu_power_monitor_t *mon = (cpu_power_monitor_t *)arg;
    int fd = mon->pipe_fd;
    if (fd < 0) {
        return NULL;
    }
    FILE *fp = fdopen(fd, "r");
    if (!fp) {
        return NULL;
    }

    char line[1024];
    while (!mon->stop_flag && fgets(line, sizeof(line), fp) != NULL) {
        int ok = 0;
        double mw = parse_cpu_power_mw_line(line, &ok);
        if (ok) {
            pthread_mutex_lock(&mon->lock);
            if (mon->sample_count == mon->sample_cap) {
                size_t new_cap = (mon->sample_cap == 0) ? 64 : mon->sample_cap * 2;
                double *resized = (double *)realloc(mon->samples_mw, new_cap * sizeof(double));
                if (resized) {
                    mon->samples_mw = resized;
                    mon->sample_cap = new_cap;
                }
            }
            if (mon->sample_count < mon->sample_cap) {
                mon->samples_mw[mon->sample_count++] = mw;
                if (mon->sample_count == 1 || mw > mon->max_mw) {
                    mon->max_mw = mw;
                }
                mon->sum_mw += mw;
            }
            pthread_mutex_unlock(&mon->lock);
        }
    }

    fclose(fp);
    mon->pipe_fd = -1;
    return NULL;
}

static void power_monitor_init(cpu_power_monitor_t *mon) {
    memset(mon, 0, sizeof(*mon));
    mon->pipe_fd = -1;
    mon->pm_pid = -1;
    mon->grep_pid = -1;
    pthread_mutex_init(&mon->lock, NULL);
}

static void power_monitor_destroy(cpu_power_monitor_t *mon) {
    free(mon->samples_mw);
    mon->samples_mw = NULL;
    pthread_mutex_destroy(&mon->lock);
}

static void power_monitor_prompt_sudo(cpu_power_monitor_t *mon) {
    mon->enabled = 0;
    mon->sudo_pw[0] = '\0';

#if !defined(__APPLE__) || !defined(__MACH__)
    printf("[!] Non-macOS platform detected; skipping sudo powermetrics CPU power sampling.\n\n");
    return;
#else
    if (!isatty(STDIN_FILENO)) {
        printf("[!] Non-interactive stdin; skipping sudo powermetrics prompt.\n\n");
        return;
    }

    for (int attempt = 0; attempt < 3; attempt++) {
        struct termios old_tio, new_tio;
        tcgetattr(STDIN_FILENO, &old_tio);
        new_tio = old_tio;
        new_tio.c_lflag &= (tcflag_t)(~ECHO);

        printf("[sudo] Enter password to enable CPU powermetrics sampling (or Enter to skip): ");
        fflush(stdout);
        tcsetattr(STDIN_FILENO, TCSANOW, &new_tio);

        char buf[256];
        char *got = fgets(buf, sizeof(buf), stdin);

        tcsetattr(STDIN_FILENO, TCSANOW, &old_tio);
        printf("\n");

        if (!got) {
            printf("[!] Skipping CPU powermetrics sampling.\n\n");
            return;
        }
        size_t len = strlen(buf);
        while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) {
            buf[--len] = '\0';
        }
        if (len == 0) {
            printf("[!] Skipping CPU powermetrics sampling.\n\n");
            return;
        }

        int p_in[2], p_out[2];
        if (pipe(p_in) == 0 && pipe(p_out) == 0) {
            pid_t pid = fork();
            if (pid == 0) {
                dup2(p_in[0], STDIN_FILENO);
                dup2(p_out[1], STDOUT_FILENO);
                dup2(p_out[1], STDERR_FILENO);
                close(p_in[0]);
                close(p_in[1]);
                close(p_out[0]);
                close(p_out[1]);
                execl("/usr/bin/sudo", "sudo", "-S", "-k", "-v", (char *)NULL);
                _exit(127);
            }
            close(p_in[0]);
            close(p_out[1]);
            if (pid > 0) {
                ssize_t w = write(p_in[1], buf, len);
                (void)w;
                ssize_t n2 = write(p_in[1], "\n", 1);
                (void)n2;
            }
            close(p_in[1]);
            char discard[128];
            while (read(p_out[0], discard, sizeof(discard)) > 0) {}
            close(p_out[0]);
            int status = 0;
            if (pid > 0) waitpid(pid, &status, 0);

            if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
                snprintf(mon->sudo_pw, sizeof(mon->sudo_pw), "%s", buf);
                memset(buf, 0, sizeof(buf));
                mon->enabled = 1;
                printf("[+] Sudo authenticated for CPU powermetrics.\n\n");
                return;
            }
        }
        memset(buf, 0, sizeof(buf));
        printf("[!] Incorrect password (attempt %d/3).\n", attempt + 1);
    }

    printf("[!] Continuing without live powermetrics CPU power readings.\n\n");
#endif
}

static void power_monitor_start(cpu_power_monitor_t *mon) {
    pthread_mutex_lock(&mon->lock);
    mon->sample_count = 0;
    mon->max_mw = 0.0;
    mon->sum_mw = 0.0;
    pthread_mutex_unlock(&mon->lock);

    mon->stop_flag = 0;
    if (!mon->enabled || mon->sudo_pw[0] == '\0') {
        return;
    }

#if defined(__APPLE__) && defined(__MACH__)
    int pm_to_grep[2];
    int grep_to_parent[2];
    int pw_pipe[2];
    if (pipe(pm_to_grep) != 0 || pipe(grep_to_parent) != 0 || pipe(pw_pipe) != 0) {
        return;
    }

    pid_t pm_pid = fork();
    if (pm_pid == 0) {
        dup2(pw_pipe[0], STDIN_FILENO);
        dup2(pm_to_grep[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        close(pw_pipe[0]);
        close(pw_pipe[1]);
        close(pm_to_grep[0]);
        close(pm_to_grep[1]);
        close(grep_to_parent[0]);
        close(grep_to_parent[1]);
        execl("/usr/bin/sudo", "sudo", "-S", "-p", "",
              "/usr/bin/powermetrics", "-i", "500", "--samplers", "cpu_power", (char *)NULL);
        _exit(127);
    }

    pid_t grep_pid = fork();
    if (grep_pid == 0) {
        dup2(pm_to_grep[0], STDIN_FILENO);
        dup2(grep_to_parent[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        close(pw_pipe[0]);
        close(pw_pipe[1]);
        close(pm_to_grep[0]);
        close(pm_to_grep[1]);
        close(grep_to_parent[0]);
        close(grep_to_parent[1]);
        execl("/usr/bin/grep", "grep", "--line-buffered", "CPU Power", (char *)NULL);
        _exit(127);
    }

    close(pw_pipe[0]);
    close(pm_to_grep[0]);
    close(pm_to_grep[1]);
    close(grep_to_parent[1]);

    if (pm_pid > 0) {
        size_t pw_len = strlen(mon->sudo_pw);
        ssize_t w1 = write(pw_pipe[1], mon->sudo_pw, pw_len);
        (void)w1;
        ssize_t w2 = write(pw_pipe[1], "\n", 1);
        (void)w2;
    }
    close(pw_pipe[1]);

    mon->pm_pid = pm_pid;
    mon->grep_pid = grep_pid;
    mon->pipe_fd = grep_to_parent[0];

    if (mon->pipe_fd >= 0) {
        pthread_create(&mon->reader_tid, NULL, power_reader_thread_fn, mon);
    }
#endif
}

static void power_monitor_stop(cpu_power_monitor_t *mon, double *out_max_mw, double *out_avg_mw, size_t *out_count) {
    mon->stop_flag = 1;

#if defined(__APPLE__) && defined(__MACH__)
    if (mon->grep_pid > 0) {
        kill(mon->grep_pid, SIGTERM);
    }
    if (mon->pm_pid > 0) {
        kill(mon->pm_pid, SIGTERM);
    }
    if (mon->pipe_fd >= 0) {
        /* Unblock reader if needed */
        close(mon->pipe_fd);
        mon->pipe_fd = -1;
    }
    if (mon->reader_tid != (pthread_t)0) {
        pthread_join(mon->reader_tid, NULL);
        mon->reader_tid = (pthread_t)0;
    }
    int status = 0;
    if (mon->grep_pid > 0) {
        waitpid(mon->grep_pid, &status, 0);
        mon->grep_pid = -1;
    }
    if (mon->pm_pid > 0) {
        waitpid(mon->pm_pid, &status, 0);
        mon->pm_pid = -1;
    }
#endif

    pthread_mutex_lock(&mon->lock);
    if (out_count) *out_count = mon->sample_count;
    if (mon->sample_count > 0) {
        if (out_max_mw) *out_max_mw = mon->max_mw;
        if (out_avg_mw) *out_avg_mw = mon->sum_mw / (double)mon->sample_count;
    } else {
        if (out_max_mw) *out_max_mw = -1.0;
        if (out_avg_mw) *out_avg_mw = -1.0;
    }
    pthread_mutex_unlock(&mon->lock);
}

/* ---------------------------------------------------------
 * 3. Method A: Classical BIGINT Newton-Raphson (Division-Heavy)
 *    Matches classical_bigint_sqrt(n, digits) in v3
 * --------------------------------------------------------- */
static int classical_bigint_sqrt(mpz_t rop, unsigned long n, long digits) {
    mpz_t scale, scaled_n, x, q, x_next;
    mpz_init(scale);
    mpz_init(scaled_n);
    mpz_init(x);
    mpz_init(q);
    mpz_init(x_next);

    /* scale = 10 ** (2 * digits) */
    mpz_ui_pow_ui(scale, 10UL, (unsigned long)(2L * digits));
    mpz_mul_ui(scaled_n, scale, n);

    /* x = 1 << ((scaled_n.bit_length() + 1) // 2) */
    mp_bitcnt_t bit_len = mpz_sizeinbase(scaled_n, 2);
    mpz_set_ui(x, 1UL);
    mpz_mul_2exp(x, x, (bit_len + 1UL) / 2UL);

    while (1) {
        if (check_memory_guard() != 0) {
            mpz_clear(scale);
            mpz_clear(scaled_n);
            mpz_clear(x);
            mpz_clear(q);
            mpz_clear(x_next);
            return -1;
        }
        /* x_next = (x + scaled_n // x) >> 1 */
        mpz_fdiv_q(q, scaled_n, x);
        mpz_add(x_next, x, q);
        mpz_fdiv_q_2exp(x_next, x_next, 1UL);

        if (mpz_cmp(x_next, x) >= 0) {
            mpz_set(rop, x);
            break;
        }
        mpz_set(x, x_next);
    }

    mpz_clear(scale);
    mpz_clear(scaled_n);
    mpz_clear(x);
    mpz_clear(q);
    mpz_clear(x_next);
    return 0;
}

/* ---------------------------------------------------------
 * 4. Method B: Primed Hemispheric Lattice Solver
 *    Matches prime_single_thread_inv_sqrt, compute_component_step,
 *    combine_hemispheric_branches, and hemispheric_lattice_sqrt
 * --------------------------------------------------------- */
static int prime_single_thread_inv_sqrt(mpz_t rop, unsigned long target, mp_bitcnt_t prime_bits) {
    if (check_memory_guard() != 0) return -1;

    mpz_t inv_sqrt, three_bits, sq_bits, term_bits, prod, next_inv_sqrt;
    mpz_init(inv_sqrt);
    mpz_init(three_bits);
    mpz_init(sq_bits);
    mpz_init(term_bits);
    mpz_init(prod);
    mpz_init(next_inv_sqrt);

    /* inv_sqrt = (11 << prime_bits) // target */
    mpz_set_ui(inv_sqrt, 11UL);
    mpz_mul_2exp(inv_sqrt, inv_sqrt, prime_bits);
    mpz_fdiv_q_ui(inv_sqrt, inv_sqrt, target);

    /* three_bits = 3 << (2 * prime_bits); shift_back = 2 * prime_bits + 1 */
    mp_bitcnt_t two_p = 2UL * prime_bits;
    mp_bitcnt_t shift_back = two_p + 1UL;
    mpz_set_ui(three_bits, 3UL);
    mpz_mul_2exp(three_bits, three_bits, two_p);

    for (int iter = 0; iter < 14; iter++) {
        if (check_memory_guard() != 0) {
            mpz_clear(inv_sqrt);
            mpz_clear(three_bits);
            mpz_clear(sq_bits);
            mpz_clear(term_bits);
            mpz_clear(prod);
            mpz_clear(next_inv_sqrt);
            return -1;
        }
        mpz_mul(sq_bits, inv_sqrt, inv_sqrt);
        mpz_mul_ui(term_bits, sq_bits, target);
        mpz_sub(term_bits, three_bits, term_bits);
        mpz_mul(prod, inv_sqrt, term_bits);
        mpz_fdiv_q_2exp(next_inv_sqrt, prod, shift_back);

        if (mpz_cmp(next_inv_sqrt, inv_sqrt) == 0) {
            break;
        }
        mpz_set(inv_sqrt, next_inv_sqrt);
    }

    mpz_set(rop, inv_sqrt);

    mpz_clear(inv_sqrt);
    mpz_clear(three_bits);
    mpz_clear(sq_bits);
    mpz_clear(term_bits);
    mpz_clear(prod);
    mpz_clear(next_inv_sqrt);
    return 0;
}

static void *compute_component_step_thread(void *arg) {
    branch_worker_arg_t *w = (branch_worker_arg_t *)arg;
    double t_cpu0 = now_thread_cpu_sec();

    mpz_t lower_mask, current_lower, low_injection, active_lower, active;
    mpz_t three_bits, sq_bits, term_bits, prod, updated, out_val;
    mpz_init(lower_mask);
    mpz_init(current_lower);
    mpz_init(low_injection);
    mpz_init(active_lower);
    mpz_init(active);
    mpz_init(three_bits);
    mpz_init(sq_bits);
    mpz_init(term_bits);
    mpz_init(prod);
    mpz_init(updated);
    mpz_init(out_val);

    if (w->lower_bits > 0) {
        /* lower_mask = (1 << lower_bits) - 1 */
        mpz_set_ui(lower_mask, 1UL);
        mpz_mul_2exp(lower_mask, lower_mask, w->lower_bits);
        mpz_sub_ui(lower_mask, lower_mask, 1UL);

        /* low_injection = ((weight << lower_bits) // target) >> 2 */
        mpz_set_ui(low_injection, (unsigned long)w->weight);
        mpz_mul_2exp(low_injection, low_injection, w->lower_bits);
        mpz_fdiv_q_ui(low_injection, low_injection, w->target);
        mpz_fdiv_q_2exp(low_injection, low_injection, 2UL);

        /* current_lower = current_inv_sqrt & lower_mask */
        mpz_and(current_lower, *w->current_inv_sqrt, lower_mask);

        /* active_lower = (current_lower + low_injection) & lower_mask */
        mpz_add(active_lower, current_lower, low_injection);
        mpz_and(active_lower, active_lower, lower_mask);

        /* active = primed_upper + active_lower */
        mpz_add(active, *w->primed_upper, active_lower);
    } else {
        mpz_set(active, *w->primed_upper);
    }

    mp_bitcnt_t two_full = 2UL * w->full_bits;
    mp_bitcnt_t shift_back = two_full + 1UL;
    mpz_set_ui(three_bits, 3UL);
    mpz_mul_2exp(three_bits, three_bits, two_full);

    mpz_mul(sq_bits, active, active);
    mpz_mul_ui(term_bits, sq_bits, w->target);
    mpz_sub(term_bits, three_bits, term_bits);
    mpz_mul(prod, active, term_bits);
    mpz_fdiv_q_2exp(updated, prod, shift_back);

    if (w->lower_bits > 0) {
        mpz_and(updated, updated, lower_mask);
        mpz_add(out_val, *w->primed_upper, updated);
    } else {
        mpz_set(out_val, *w->primed_upper);
    }

    mpz_set(*w->out_part, out_val);
    w->status = 0;
    w->worker_cpu_sec = now_thread_cpu_sec() - t_cpu0;

    mpz_clear(lower_mask);
    mpz_clear(current_lower);
    mpz_clear(low_injection);
    mpz_clear(active_lower);
    mpz_clear(active);
    mpz_clear(three_bits);
    mpz_clear(sq_bits);
    mpz_clear(term_bits);
    mpz_clear(prod);
    mpz_clear(updated);
    mpz_clear(out_val);
    return NULL;
}

static void combine_hemispheric_branches(
    mpz_t rop,
    mpz_t *branch_parts,
    int num_parts,
    const mpz_t primed_upper,
    mp_bitcnt_t lower_bits
) {
    if (lower_bits == 0 || num_parts <= 0) {
        mpz_set(rop, primed_upper);
        return;
    }

    mpz_t lower_mask, total_lower, masked_part, combined_lower;
    mpz_init(lower_mask);
    mpz_init(total_lower);
    mpz_init(masked_part);
    mpz_init(combined_lower);

    mpz_set_ui(lower_mask, 1UL);
    mpz_mul_2exp(lower_mask, lower_mask, lower_bits);
    mpz_sub_ui(lower_mask, lower_mask, 1UL);

    mpz_set_ui(total_lower, 0UL);
    for (int i = 0; i < num_parts; i++) {
        mpz_and(masked_part, branch_parts[i], lower_mask);
        mpz_add(total_lower, total_lower, masked_part);
    }

    mpz_fdiv_q_ui(combined_lower, total_lower, (unsigned long)num_parts);
    mpz_and(combined_lower, combined_lower, lower_mask);
    mpz_add(rop, primed_upper, combined_lower);

    mpz_clear(lower_mask);
    mpz_clear(total_lower);
    mpz_clear(masked_part);
    mpz_clear(combined_lower);
}

static int build_component_weights(split_mode_t mode, int *weights, int max_count) {
    if (max_count < 4) return 0;
    if (mode == SPLIT_4_10_1) {
        /* [4, (2, 5), 1] -> weights: 4, 7, 1 */
        weights[0] = 4;
        weights[1] = 2 + 5;
        weights[2] = 1;
        return 3;
    } else {
        /* [4, (4, 7)] -> weights: 4, 11 */
        weights[0] = 4;
        weights[1] = 4 + 7;
        return 2;
    }
}

static int hemispheric_lattice_sqrt(
    mpz_t rop,
    long digits,
    long prime_digits,
    int max_workers,
    split_mode_t split_mode,
    mp_bitcnt_t *out_prime_bits,
    mp_bitcnt_t *out_lower_bits,
    mp_bitcnt_t *out_max_low_inj_bits,
    int *out_steps,
    double *out_worker_cpu_sec
) {
    const unsigned long target = TARGET_VALUE;
    mp_bitcnt_t full_bits = (mp_bitcnt_t)((double)digits * DEFAULT_BITS_PER_DIGIT) + 64UL;
    long eff_prime_digits = (prime_digits < digits) ? prime_digits : digits;
    if (eff_prime_digits < 0) eff_prime_digits = 0;
    mp_bitcnt_t prime_bits = (mp_bitcnt_t)((double)eff_prime_digits * DEFAULT_BITS_PER_DIGIT) + 64UL;
    if (prime_bits > full_bits) prime_bits = full_bits;
    mp_bitcnt_t lower_bits = full_bits - prime_bits;

    int weights[8];
    int num_components = build_component_weights(split_mode, weights, 8);
    int max_weight = 1;
    for (int i = 0; i < num_components; i++) {
        if (weights[i] > max_weight) max_weight = weights[i];
    }

    mpz_t primed_inv_sqrt, primed_upper, combined_inv_sqrt, max_low_inj, sqrt_binary, ten_pow, prod;
    mpz_init(primed_inv_sqrt);
    mpz_init(primed_upper);
    mpz_init(combined_inv_sqrt);
    mpz_init(max_low_inj);
    mpz_init(sqrt_binary);
    mpz_init(ten_pow);
    mpz_init(prod);

    if (lower_bits > 0) {
        mpz_set_ui(max_low_inj, (unsigned long)max_weight);
        mpz_mul_2exp(max_low_inj, max_low_inj, lower_bits);
        mpz_fdiv_q_ui(max_low_inj, max_low_inj, target);
        mpz_fdiv_q_2exp(max_low_inj, max_low_inj, 2UL);
    } else {
        mpz_set_ui(max_low_inj, 0UL);
    }

    if (out_prime_bits) *out_prime_bits = prime_bits;
    if (out_lower_bits) *out_lower_bits = lower_bits;
    if (out_max_low_inj_bits) {
        *out_max_low_inj_bits = (mpz_sgn(max_low_inj) > 0) ? mpz_sizeinbase(max_low_inj, 2) : 0UL;
    }

    if (prime_single_thread_inv_sqrt(primed_inv_sqrt, target, prime_bits) != 0)    {
            mpz_clear(primed_inv_sqrt); mpz_clear(primed_upper); mpz_clear(combined_inv_sqrt);
            mpz_clear(max_low_inj); mpz_clear(sqrt_binary); mpz_clear(ten_pow); mpz_clear(prod);
            return -1;
        }

        /* primed_upper_bits = primed_inv_sqrt << lower_bits */
        mpz_set(primed_upper, primed_inv_sqrt);
        if (lower_bits > 0) {
            mpz_mul_2exp(primed_upper, primed_upper, lower_bits);
        }
        mpz_set(combined_inv_sqrt, primed_upper);

        int steps = 0;
        if (lower_bits > 0 && prime_bits > 0) {
            double ratio_log2 = log((double)full_bits / (double)prime_bits) / log(2.0);
            steps = (int)ceil(ratio_log2) + 2;
            if (steps < 1) steps = 1;
        }
        if (out_steps) *out_steps = steps;

        int workers = (max_workers < 1) ? 1 : max_workers;
        if (workers > num_components) workers = num_components;

        double total_worker_cpu = 0.0;

        if (steps > 0 && lower_bits > 0) {
            mpz_t *step_parts = (mpz_t *)calloc((size_t)num_components, sizeof(mpz_t));
            branch_worker_arg_t *args = (branch_worker_arg_t *)calloc((size_t)num_components, sizeof(branch_worker_arg_t));
            pthread_t *tids = (pthread_t *)calloc((size_t)workers, sizeof(pthread_t));

            for (int i = 0; i < num_components; i++) {
                mpz_init(step_parts[i]);
            }

            for (int s = 0; s < steps; s++) {
                if (check_memory_guard() != 0) {
                    for (int i = 0; i < num_components; i++) mpz_clear(step_parts[i]);
                    free(step_parts); free(args); free(tids);
                    mpz_clear(primed_inv_sqrt); mpz_clear(primed_upper); mpz_clear(combined_inv_sqrt);
                    mpz_clear(max_low_inj); mpz_clear(sqrt_binary); mpz_clear(ten_pow); mpz_clear(prod);
                    return -1;
                }

                for (int i = 0; i < num_components; i++) {
                    args[i].weight = weights[i];
                    args[i].target = target;
                    args[i].full_bits = full_bits;
                    args[i].prime_bits = prime_bits;
                    args[i].lower_bits = lower_bits;
                    args[i].steps = 1;
                    args[i].current_inv_sqrt = &combined_inv_sqrt;
                    args[i].primed_upper = &primed_upper;
                    args[i].out_part = &step_parts[i];
                    args[i].worker_cpu_sec = 0.0;
                    args[i].status = -1;
                }

                int idx = 0;
                while (idx < num_components) {
                    int batch = num_components - idx;
                    if (batch > workers) batch = workers;
                    if (batch == 1) {
                        compute_component_step_thread(&args[idx]);
                        total_worker_cpu += args[idx].worker_cpu_sec;
                    } else {
                        for (int b = 0; b < batch; b++) {
                            pthread_create(&tids[b], NULL, compute_component_step_thread, &args[idx + b]);
                        }
                        for (int b = 0; b < batch; b++) {
                            pthread_join(tids[b], NULL);
                            total_worker_cpu += args[idx + b].worker_cpu_sec;
                        }
                    }
                    idx += batch;
                }

                combine_hemispheric_branches(
                    combined_inv_sqrt,
                    step_parts,
                    num_components,
                    primed_upper,
                    lower_bits
                );
            }

            for (int i = 0; i < num_components; i++) {
                mpz_clear(step_parts[i]);
            }
            free(step_parts);
            free(args);
            free(tids);
        }

        if (out_worker_cpu_sec) *out_worker_cpu_sec = total_worker_cpu;

        /* sqrt_binary = target * combined_inv_sqrt; return (sqrt_binary * (10 ** digits)) >> full_bits */
        mpz_mul_ui(sqrt_binary, combined_inv_sqrt, target);
        mpz_ui_pow_ui(ten_pow, 10UL, (unsigned long)digits);
        mpz_mul(prod, sqrt_binary, ten_pow);
        mpz_fdiv_q_2exp(rop, prod, full_bits);

        mpz_clear(primed_inv_sqrt);
        mpz_clear(primed_upper);
        mpz_clear(combined_inv_sqrt);
        mpz_clear(max_low_inj);
        mpz_clear(sqrt_binary);
        mpz_clear(ten_pow);
        mpz_clear(prod);
        return 0;
    }

    static long first_mismatch_index(const char *s_ref, const char *s_h) {
        long i = 0;
        while (s_ref[i] != '\0' && s_h[i] != '\0') {
            if (s_ref[i] != s_h[i]) {
                return i;
            }
            i++;
        }
        return i;
    }

    static const char *parse_split_mode_str(const char *str) {
        if (str && strcmp(str, "4_4_7") == 0) return "4_4_7";
        return "4_10_1";
    }

    static split_mode_t to_split_mode_enum(const char *mode_str) {
        if (mode_str && strcmp(mode_str, "4_4_7") == 0) return SPLIT_4_4_7;
        return SPLIT_4_10_1;
    }

    static void print_telemetry_block(const char *label, const run_telemetry_t *t) {
        long logical_cores = get_logical_cpu_count();
        double pct_all_cores = (t->wall_sec > 0.0 && logical_cores > 0)
            ? (t->avg_core_util / (double)logical_cores) * 100.0
            : 0.0;

        printf("  Wall Time      : %.4fs\n", t->wall_sec);
        printf("  CPU Time       : %.4fs total (user=%.4fs, sys=%.4fs)\n",
               t->total_cpu_sec, t->user_cpu_sec, t->sys_cpu_sec);
        printf("  CPU Utilization: %.2fx cores (%.1f%% of %ld logical cores)\n",
               t->avg_core_util, pct_all_cores, logical_cores);
        printf("  Peak RAM       : %.2f MB\n", t->peak_ram_mb);
        if (t->power_samples > 0 && t->max_cpu_mw >= 0.0 && t->avg_cpu_mw >= 0.0) {
            printf("  Peak CPU Power : %.1f mW (n=%zu)\n", t->max_cpu_mw, t->power_samples);
            printf("  Avg CPU Power  : %.1f mW (n=%zu)\n", t->avg_cpu_mw, t->power_samples);
        } else {
            printf("  Peak CPU Power : N/A\n");
            printf("  Avg CPU Power  : N/A\n");
        }
        (void)label;
    }

    static int run_sweep_17152_17168(
        long sweep_digits,
        int max_workers,
        const char *split_mode_str,
        const char *csv_path,
        cpu_power_monitor_t *power_mon
    ) {
        split_mode_t mode = to_split_mode_enum(split_mode_str);
        mp_bitcnt_t full_bits = (mp_bitcnt_t)((double)sweep_digits * DEFAULT_BITS_PER_DIGIT) + 64UL;

        int weights[8];
        int num_comp = build_component_weights(mode, weights, 8);
        int max_weight = 1;
        for (int i = 0; i < num_comp; i++) {
            if (weights[i] > max_weight) max_weight = weights[i];
        }

        FILE *fp = fopen(csv_path, "w");
        if (!fp) {
            fprintf(stderr, "Failed to open CSV '%s': %s\n", csv_path, strerror(errno));
            return 1;
        }

        fprintf(fp,
            "prime_digits,prime_bits,lower_bits,max_low_injection_bits,"
            "first_mismatch_decimal,doubling_ratio,hemi_time_sec,"
            "user_cpu_sec,sys_cpu_sec,avg_core_util,peak_ram_mb,avg_cpu_mw,max_cpu_mw\n"
        );
        fflush(fp);

        mpz_t res_ref, res_h;
        mpz_init(res_ref);
        mpz_init(res_h);

        double t_ref0 = now_monotonic_sec();
        if (classical_bigint_sqrt(res_ref, TARGET_VALUE, sweep_digits) != 0) {
            mpz_clear(res_ref); mpz_clear(res_h); fclose(fp);
            return 1;
        }
        char *s_ref = mpz_get_str(NULL, 10, res_ref);
        printf("[Ref] Computed %ld digits of sqrt(%lu) in %.3fs\n",
               sweep_digits, TARGET_VALUE, now_monotonic_sec() - t_ref0);

        for (long p_digits = 17152L; p_digits <= 17168L; p_digits++) {
            mp_bitcnt_t p_bits = (mp_bitcnt_t)((double)p_digits * DEFAULT_BITS_PER_DIGIT) + 64UL;
            mp_bitcnt_t l_bits = (full_bits > p_bits) ? (full_bits - p_bits) : 0UL;

            mpz_t inj_tmp;
            mpz_init(inj_tmp);
            if (l_bits > 0) {
                mpz_set_ui(inj_tmp, (unsigned long)max_weight);
                mpz_mul_2exp(inj_tmp, inj_tmp, l_bits);
                mpz_fdiv_q_ui(inj_tmp, inj_tmp, TARGET_VALUE);
                mpz_fdiv_q_2exp(inj_tmp, inj_tmp, 2UL);
            }
            unsigned long max_low_inj_bits = (mpz_sgn(inj_tmp) > 0)
                ? (unsigned long)mpz_sizeinbase(inj_tmp, 2)
                : 0UL;
            mpz_clear(inj_tmp);

            double u0 = 0.0, s0 = 0.0, u1 = 0.0, s1 = 0.0;
            read_process_cpu_times(&u0, &s0);
            if (power_mon) power_monitor_start(power_mon);
            double t0 = now_monotonic_sec();

            mp_bitcnt_t out_pb = 0, out_lb = 0, out_ib = 0;
            int out_steps = 0;
            double worker_cpu = 0.0;
            int rc = hemispheric_lattice_sqrt(
                res_h,
                sweep_digits,
                p_digits,
                max_workers,
                mode,
                &out_pb,
                &out_lb,
                &out_ib,
                &out_steps,
                &worker_cpu
            );

            double dt = now_monotonic_sec() - t0;
            double max_mw = -1.0, avg_mw = -1.0;
            size_t p_samples = 0;
            if (power_mon) {
                power_monitor_stop(power_mon, &max_mw, &avg_mw, &p_samples);
            }
            read_process_cpu_times(&u1, &s1);

            if (rc != 0) {
                free(s_ref); mpz_clear(res_ref); mpz_clear(res_h); fclose(fp);
                return 1;
            }

            double du = (u1 >= u0) ? (u1 - u0) : 0.0;
            double ds = (s1 >= s0) ? (s1 - s0) : 0.0;
            double total_cpu = du + ds;
            if (worker_cpu > total_cpu) {
                total_cpu = worker_cpu;
            }
            double core_util = (dt > 0.0) ? (total_cpu / dt) : 0.0;

            char *s_h = mpz_get_str(NULL, 10, res_h);
            long first_idx = first_mismatch_index(s_ref, s_h);
            long first_decimal = (first_idx > 2L) ? (first_idx - 2L) : 0L;
            double ratio = (p_digits > 0) ? ((double)first_decimal / (double)p_digits) : 0.0;
            double peak_mb = get_peak_ram_mb();

            fprintf(fp, "%ld,%lu,%lu,%lu,%ld,%.4f,%.4f,%.4f,%.4f,%.2f,%.2f,%.1f,%.1f\n",
                    p_digits,
                    (unsigned long)p_bits,
                    (unsigned long)l_bits,
                    max_low_inj_bits,
                    first_decimal,
                    ratio,
                    dt,
                    du,
                    ds,
                    core_util,
                    peak_mb,
                    avg_mw,
                    max_mw);
            fflush(fp);

            printf("prime_digits=%ld | prime_bits=%lu | mismatch_dec=%ld (%.4fx) | "
                   "time=%.3fs | cpu_util=%.2fx\n",
                   p_digits, (unsigned long)p_bits, first_decimal, ratio, dt, core_util);

            free(s_h);
        }

        free(s_ref);
        mpz_clear(res_ref);
        mpz_clear(res_h);
        fclose(fp);
        printf("[+] Saved sweep results to %s\n", csv_path);
        return 0;
    }

    static int run_benchmark_v3(
        long digits,
        long prime_digits,
        int num_workers,
        const char *split_mode_str,
        cpu_power_monitor_t *power_mon
    ) {
        split_mode_t mode = to_split_mode_enum(split_mode_str);
        printf("=== Primed Hemispheric Benchmark: sqrt(%lu) to %ld Digits ===\n", TARGET_VALUE, digits);
        printf("Locked Prime Band: first %ld digits | Workers: %d | Mode: %s\n\n",
               prime_digits, num_workers, split_mode_str);

        mpz_t res_classical, res_hemi;
        mpz_init(res_classical);
        mpz_init(res_hemi);

        run_telemetry_t tel_c;
        memset(&tel_c, 0, sizeof(tel_c));

        double u0 = 0.0, s0 = 0.0, u1 = 0.0, s1 = 0.0;
        read_process_cpu_times(&u0, &s0);
        if (power_mon) power_monitor_start(power_mon);
        double t0 = now_monotonic_sec();

        int rc_c = classical_bigint_sqrt(res_classical, TARGET_VALUE, digits);

        tel_c.wall_sec = now_monotonic_sec() - t0;
        if (power_mon) {
            power_monitor_stop(power_mon, &tel_c.max_cpu_mw, &tel_c.avg_cpu_mw, &tel_c.power_samples);
        }
        read_process_cpu_times(&u1, &s1);
        tel_c.user_cpu_sec = (u1 >= u0) ? (u1 - u0) : 0.0;
        tel_c.sys_cpu_sec = (s1 >= s0) ? (s1 - s0) : 0.0;
        tel_c.total_cpu_sec = tel_c.user_cpu_sec + tel_c.sys_cpu_sec;
        tel_c.avg_core_util = (tel_c.wall_sec > 0.0) ? (tel_c.total_cpu_sec / tel_c.wall_sec) : 0.0;
        tel_c.peak_ram_mb = get_peak_ram_mb();

        if (rc_c != 0) {
            mpz_clear(res_classical); mpz_clear(res_hemi);
            return 1;
        }

        printf("[1/2] Classical Newton-Raphson:\n");
        print_telemetry_block("Classical", &tel_c);
        printf("\n");

        run_telemetry_t tel_h;
        memset(&tel_h, 0, sizeof(tel_h));
        mp_bitcnt_t p_bits = 0, l_bits = 0, inj_bits = 0;
        int steps_used = 0;
        double worker_cpu = 0.0;

        read_process_cpu_times(&u0, &s0);
        if (power_mon) power_monitor_start(power_mon);
        double t2 = now_monotonic_sec();

        int rc_h = hemispheric_lattice_sqrt(
            res_hemi,
            digits,
            prime_digits,
            num_workers,
            mode,
            &p_bits,
            &l_bits,
            &inj_bits,
            &steps_used,
            &worker_cpu
        );

        tel_h.wall_sec = now_monotonic_sec() - t2;
        if (power_mon) {
            power_monitor_stop(power_mon, &tel_h.max_cpu_mw, &tel_h.avg_cpu_mw, &tel_h.power_samples);
        }
        read_process_cpu_times(&u1, &s1);
        tel_h.user_cpu_sec = (u1 >= u0) ? (u1 - u0) : 0.0;
        tel_h.sys_cpu_sec = (s1 >= s0) ? (s1 - s0) : 0.0;
        tel_h.total_cpu_sec = tel_h.user_cpu_sec + tel_h.sys_cpu_sec;
        if (worker_cpu > tel_h.total_cpu_sec) {
            tel_h.total_cpu_sec = worker_cpu;
        }
        tel_h.avg_core_util = (tel_h.wall_sec > 0.0) ? (tel_h.total_cpu_sec / tel_h.wall_sec) : 0.0;
        tel_h.peak_ram_mb = get_peak_ram_mb();

        if (rc_h != 0) {
            mpz_clear(res_classical); mpz_clear(res_hemi);
            return 1;
        }

        printf("[2/2] Primed Hemispheric Solver (steps=%d, prime_bits=%lu, lower_bits=%lu, max_inj_bits=%lu):\n",
               steps_used, (unsigned long)p_bits, (unsigned long)l_bits, (unsigned long)inj_bits);
        print_telemetry_block("Hemispheric", &tel_h);
        printf("\n");

        char *s_class = mpz_get_str(NULL, 10, res_classical);
        char *s_hemi = mpz_get_str(NULL, 10, res_hemi);

        mpz_t diff;
        mpz_init(diff);
        mpz_sub(diff, res_classical, res_hemi);
        mpz_abs(diff, diff);

        int exact_match = (mpz_cmp_ui(diff, 1UL) <= 0);
        double speedup = (tel_h.wall_sec > 0.0) ? (tel_c.wall_sec / tel_h.wall_sec) : 0.0;

        printf("-------------------------------------------------------\n");
        printf("Exact Digit Match: %s\n", exact_match ? "YES (0 error)" : "NO...");
        if (!exact_match) {
            long first_mismatch = first_mismatch_index(s_class, s_hemi);
            long total_len = (long)strlen(s_class);
            long dec_places = (first_mismatch > 2L) ? (first_mismatch - 2L) : 0L;
            printf("      First digit mismatch at index %ld (of %ld total digits; %ld decimal places deep)\n",
                   first_mismatch, total_len, dec_places);
        }

        size_t len_h = strlen(s_hemi);
        char first20[24] = {0};
        if (len_h > 22) {
            memcpy(first20, s_hemi + 2, 20);
            first20[20] = '\0';
        } else {
            snprintf(first20, sizeof(first20), "%s", s_hemi);
        }

        char last15[20] = {0};
        if (len_h >= 15) {
            memcpy(last15, s_hemi + (len_h - 15), 15);
            last15[15] = '\0';
        } else {
            snprintf(last15, sizeof(last15), "%s", s_hemi);
        }

        printf("First 20 digits:   11.%s...\n", first20);
        printf("Last 15 digits:    ...%s\n", last15);
        printf("Speed Ratio:       %.2fx (Hemispheric vs Classical)\n", speedup);

        mpz_clear(diff);
        free(s_class);
        free(s_hemi);
        mpz_clear(res_classical);
        mpz_clear(res_hemi);
        return 0;
    }

    int main(int argc, char **argv) {
        const char *cmd = "full";
        long digits = DEFAULT_DIGITS;
        long sweep_digits = DEFAULT_SWEEP_DIGITS;
        long prime_digits = DEFAULT_PRIME_DIGITS;
        int num_workers = DEFAULT_NUM_WORKERS;
        const char *split_mode_str = "4_10_1";
        const char *csv_path = "sweep_17152_17168.csv";
        int enable_power = 0;

        int arg_idx = 1;
        if (arg_idx < argc && argv[arg_idx][0] != '-') {
            if (strcmp(argv[arg_idx], "sweep") == 0 ||
                strcmp(argv[arg_idx], "bench") == 0 ||
                strcmp(argv[arg_idx], "full") == 0) {
                cmd = argv[arg_idx];
                arg_idx++;
            }
        }

        int pos = 0;
        for (int i = arg_idx; i < argc; i++) {
            if (strcmp(argv[i], "--power") == 0) {
                enable_power = 1;
                continue;
            }
            if (strcmp(cmd, "sweep") == 0) {
                if (pos == 0) sweep_digits = strtol(argv[i], NULL, 10);
                else if (pos == 1) num_workers = atoi(argv[i]);
                else if (pos == 2) split_mode_str = parse_split_mode_str(argv[i]);
                else if (pos == 3) csv_path = argv[i];
            } else if (strcmp(cmd, "bench") == 0) {
                if (pos == 0) digits = strtol(argv[i], NULL, 10);
                else if (pos == 1) prime_digits = strtol(argv[i], NULL, 10);
                else if (pos == 2) num_workers = atoi(argv[i]);
                else if (pos == 3) split_mode_str = parse_split_mode_str(argv[i]);
            } else {
                /* full */
                if (pos == 0) digits = strtol(argv[i], NULL, 10);
                else if (pos == 1) prime_digits = strtol(argv[i], NULL, 10);
                else if (pos == 2) num_workers = atoi(argv[i]);
                else if (pos == 3) split_mode_str = parse_split_mode_str(argv[i]);
                else if (pos == 4) csv_path = argv[i];
            }
            pos++;
        }

        if (num_workers < 1) num_workers = 1;
        if (sweep_digits < 20000L) sweep_digits = 20000L;
        if (digits < 100L) digits = 100L;

        cpu_power_monitor_t power_mon;
        power_monitor_init(&power_mon);
        if (enable_power) {
            power_monitor_prompt_sudo(&power_mon);
        }

        int rc = 0;
        if (strcmp(cmd, "sweep") == 0) {
            rc = run_sweep_17152_17168(sweep_digits, num_workers, split_mode_str, csv_path,
                                       enable_power ? &power_mon : NULL);
        } else if (strcmp(cmd, "bench") == 0) {
            rc = run_benchmark_v3(digits, prime_digits, num_workers, split_mode_str,
                                  enable_power ? &power_mon : NULL);
        } else {
            rc = run_sweep_17152_17168(sweep_digits, num_workers, split_mode_str, csv_path,
                                       enable_power ? &power_mon : NULL);
            if (rc == 0) {
                printf("\n");
                rc = run_benchmark_v3(digits, prime_digits, num_workers, split_mode_str,
                                      enable_power ? &power_mon : NULL);
            }
        }

        power_monitor_destroy(&power_mon);
        return rc;
    }
