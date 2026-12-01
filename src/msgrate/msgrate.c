/* -*- C -*-
 *
 * Copyright 2006 Sandia Corporation. Under the terms of Contract
 * DE-AC04-94AL85000 with Sandia Corporation, the U.S. Government
 * retains certain rights in this software.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, 
 * Boston, MA  02110-1301, USA.
 */

#include <mpi.h>
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/**
 * If we're using a GPU aware varient.
 */
#if defined(ENABLE_CUDA) && defined(ENABLE_HIP)
#error "Define only one of ENABLE_CUDA or ENABLE_HIP"
#endif

#ifdef ENABLE_CUDA
#include <cuda_runtime.h>
#endif

#ifdef ENABLE_HIP
/* Runtime-API-only header: msgrate is plain C compiled by mpicc and uses no
 * kernels.  Requires __HIP_PLATFORM_AMD__ (set by the Makefile for HIP=1).
 * Previous include, known to work on an AMD system -- restore if needed:
 * #include <hip/hip_runtime.h>
 */
#include <hip/hip_runtime_api.h>
#endif

static void
abort_app(const char *msg)
{
    perror(msg);
    MPI_Abort(MPI_COMM_WORLD, 1);
}

static void
abort_msg(const char *msg)
{
    fprintf(stderr, "%s\n", msg);
    MPI_Abort(MPI_COMM_WORLD, 1);
}

enum { debug_hostlen = 64 };

enum {
    memory_budget_disabled = 0,
    memory_budget_per_node = 1
};

enum {
    test_single_direction = 1u << 0,
    test_pair_based      = 1u << 1,
    test_pre_post        = 1u << 2,
    test_all_start       = 1u << 3,
    test_all_mask        = test_single_direction | test_pair_based |
                           test_pre_post | test_all_start
};

struct test_name {
    unsigned int bit;
    const char* cli_name;
    const char* output_name;
};

static const struct test_name test_names[] = {
    { test_single_direction, "single-direction", "single direction" },
    { test_pair_based,       "pair-based",       "pair-based" },
    { test_pre_post,         "pre-post",         "pre-post" },
    { test_all_start,        "all-start",        "all-start" }
};

enum { ntests = (int) (sizeof(test_names) / sizeof(test_names[0])) };

struct linear_bytes {
    size_t fixed_bytes;
    size_t per_message_bytes;
};

static int checked_add_size(size_t a, size_t b, size_t* out)
{
    if (b > SIZE_MAX - a) return -1;
    *out = a + b;
    return 0;
}

static int checked_mul_size(size_t a, size_t b, size_t* out)
{
    if (a != 0 && b > SIZE_MAX / a) return -1;
    *out = a * b;
    return 0;
}

static int checked_mul3_size(size_t a, size_t b, size_t c, size_t* out)
{
    size_t tmp;
    if (checked_mul_size(a, b, &tmp) != 0) return -1;
    return checked_mul_size(tmp, c, out);
}

static int parse_nonnegative_int_arg(const char* optname, const char* text, int* out)
{
    char* end = NULL;
    long long value;

    if (text == NULL || *text == '\0') {
        fprintf(stderr, "Error: %s requires an integer value\n", optname);
        return -1;
    }

    errno = 0;
    value = strtoll(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0') {
        fprintf(stderr, "Error: invalid integer for %s: %s\n", optname, text);
        return -1;
    }
    if (value < 0 || value > INT_MAX) {
        fprintf(stderr, "Error: %s out of range: %s\n", optname, text);
        return -1;
    }

    *out = (int) value;
    return 0;
}

static int parse_size_arg(const char* optname, const char* text, int allow_zero, size_t* out)
{
    char* end = NULL;
    unsigned long long value;

    if (text == NULL || *text == '\0') {
        fprintf(stderr, "Error: %s requires a byte value\n", optname);
        return -1;
    }
    if (text[0] == '-') {
        fprintf(stderr, "Error: %s must be %s integer: %s\n",
                optname, allow_zero ? "a non-negative" : "a positive", text);
        return -1;
    }

    errno = 0;
    value = strtoull(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0') {
        fprintf(stderr, "Error: invalid byte value for %s: %s\n", optname, text);
        return -1;
    }
    if ((!allow_zero && value == 0) || value > (unsigned long long) SIZE_MAX) {
        fprintf(stderr, "Error: %s out of range: %s\n", optname, text);
        return -1;
    }

    *out = (size_t) value;
    return 0;
}

static const char* valid_test_names(void)
{
    return "single-direction,pair-based,pre-post,all-start,all";
}

static int has_multi_peer_test(unsigned int selected_tests)
{
    return (selected_tests & (test_pair_based | test_pre_post | test_all_start)) != 0;
}

static int selected_buffer_slots(unsigned int selected_tests, int npeers)
{
    if (has_multi_peer_test(selected_tests)) return npeers;
    if (selected_tests & test_single_direction) return 1;
    return 0;
}

static int selected_request_slots_per_message(unsigned int selected_tests, int npeers)
{
    int max_slots = 0;

    if (selected_tests & test_single_direction) max_slots = 1;
    if ((selected_tests & test_pair_based) && max_slots < 2) max_slots = 2;
    if ((selected_tests & (test_pre_post | test_all_start)) && max_slots < 2 * npeers) {
        max_slots = 2 * npeers;
    }
    return max_slots;
}

static void trim_spaces(char** begin, char** end)
{
    while (*begin < *end && (**begin == ' ' || **begin == '\t')) ++(*begin);
    while (*begin < *end && ((*end)[-1] == ' ' || (*end)[-1] == '\t')) --(*end);
}

static int parse_test_selection(const char* text, unsigned int* out)
{
    char* copy;
    char* cursor;
    unsigned int mask = 0;
    int saw_all = 0;

    if (text == NULL || *text == '\0') {
        fprintf(stderr, "Error: --tests requires a non-empty comma-separated list; valid choices are %s\n",
                valid_test_names());
        return -1;
    }

    copy = strdup(text);
    if (copy == NULL) {
        fprintf(stderr, "Error: out of memory while parsing --tests\n");
        return -1;
    }

    cursor = copy;
    while (1) {
        char* token = cursor;
        char* end;
        int matched = 0;
        int i;

        cursor = strchr(cursor, ',');
        if (cursor != NULL) {
            *cursor = '\0';
            ++cursor;
        }

        end = token + strlen(token);
        trim_spaces(&token, &end);
        *end = '\0';
        if (*token == '\0') {
            fprintf(stderr, "Error: malformed --tests list '%s'; valid choices are %s\n",
                    text, valid_test_names());
            free(copy);
            return -1;
        }

        if (0 == strcmp(token, "all")) {
            if (mask != 0 || cursor != NULL) {
                fprintf(stderr, "Error: --tests=all must be used alone; valid choices are %s\n",
                        valid_test_names());
                free(copy);
                return -1;
            }
            saw_all = 1;
            mask = test_all_mask;
        } else {
            if (saw_all) {
                fprintf(stderr, "Error: --tests=all must be used alone; valid choices are %s\n",
                        valid_test_names());
                free(copy);
                return -1;
            }
            for (i = 0 ; i < ntests ; ++i) {
                if (0 == strcmp(token, test_names[i].cli_name)) {
                    mask |= test_names[i].bit;
                    matched = 1;
                    break;
                }
            }
            if (!matched) {
                fprintf(stderr, "Error: unknown test '%s' in --tests; valid choices are %s\n",
                        token, valid_test_names());
                free(copy);
                return -1;
            }
        }

        if (cursor == NULL) break;
    }

    free(copy);
    if (mask == 0) {
        fprintf(stderr, "Error: --tests requires at least one test; valid choices are %s\n",
                valid_test_names());
        return -1;
    }

    *out = mask;
    return 0;
}

static int build_rank_memory_line(unsigned int selected_tests, int npeers,
                                  size_t cache_bytes, size_t nbytes,
                                  int verify_enabled, struct linear_bytes* line)
{
    int buffer_slots;
    int request_slots;
    int verify_slots;
    size_t peer_arrays = 0;
    size_t payload_per_msg;
    size_t request_per_msg;
    size_t verify_per_msg = 0;
    size_t fixed_plus_cache;
    size_t per_message;

    if (npeers < 0) return -1;

    buffer_slots = selected_buffer_slots(selected_tests, npeers);
    request_slots = selected_request_slots_per_message(selected_tests, npeers);
    verify_slots = verify_enabled ? buffer_slots : 0;

    if (has_multi_peer_test(selected_tests) &&
        checked_mul_size((size_t) npeers, 2 * sizeof(int), &peer_arrays) != 0) return -1;
    if (checked_add_size(peer_arrays, cache_bytes, &fixed_plus_cache) != 0) return -1;
    if (checked_mul_size((size_t) buffer_slots, 2 * nbytes, &payload_per_msg) != 0) return -1;
    if (checked_mul_size((size_t) request_slots, sizeof(MPI_Request), &request_per_msg) != 0) return -1;
    if (verify_slots > 0 && checked_mul_size((size_t) verify_slots, nbytes, &verify_per_msg) != 0) return -1;
    if (checked_add_size(payload_per_msg, request_per_msg, &per_message) != 0) return -1;
    if (checked_add_size(per_message, verify_per_msg, &per_message) != 0) return -1;

    line->fixed_bytes = fixed_plus_cache;
    line->per_message_bytes = per_message;
    return 0;
}

static int scale_memory_line(const struct linear_bytes* in, int factor, struct linear_bytes* out)
{
    if (factor < 0) return -1;
    if (checked_mul_size(in->fixed_bytes, (size_t) factor, &out->fixed_bytes) != 0) return -1;
    if (checked_mul_size(in->per_message_bytes, (size_t) factor, &out->per_message_bytes) != 0) return -1;
    return 0;
}

static int peak_memory_bytes(const struct linear_bytes* line, size_t debug_phase_bytes,
                             int nmessages, size_t* out)
{
    size_t runtime_bytes;
    size_t message_bytes;

    if (nmessages < 0) return -1;
    if (checked_mul_size(line->per_message_bytes, (size_t) nmessages, &message_bytes) != 0) return -1;
    if (checked_add_size(line->fixed_bytes, message_bytes, &runtime_bytes) != 0) return -1;
    *out = (runtime_bytes > debug_phase_bytes) ? runtime_bytes : debug_phase_bytes;
    return 0;
}

static int max_messages_within_budget(const struct linear_bytes* line, size_t debug_phase_bytes,
                                      size_t budget_bytes, int requested_nmessages,
                                      int* selected_nmessages)
{
    size_t available;
    size_t max_messages;

    if (requested_nmessages < 1) {
        *selected_nmessages = 0;
        return 0;
    }
    if (debug_phase_bytes > budget_bytes || line->fixed_bytes > budget_bytes) {
        *selected_nmessages = 0;
        return 0;
    }
    if (line->per_message_bytes == 0) {
        *selected_nmessages = requested_nmessages;
        return 0;
    }

    available = budget_bytes - line->fixed_bytes;
    max_messages = available / line->per_message_bytes;
    if (max_messages > (size_t) requested_nmessages) {
        *selected_nmessages = requested_nmessages;
    } else {
        *selected_nmessages = (int) max_messages;
    }
    return 0;
}

static int root_debug_peak_bytes(int debug_enabled, int machine_output_enabled,
                                 int world, size_t* out)
{
#if defined(ENABLE_CUDA) || defined(ENABLE_HIP)
    size_t host_bytes;
    size_t info_bytes;

    if (!debug_enabled || machine_output_enabled) {
        *out = 0;
        return 0;
    }
    if (world < 0) return -1;
    if (checked_mul_size((size_t) world, (size_t) debug_hostlen, &host_bytes) != 0) return -1;
    if (checked_mul_size((size_t) world, 3 * sizeof(int), &info_bytes) != 0) return -1;
    return checked_add_size(host_bytes, info_bytes, out);
#else
    (void) debug_enabled;
    (void) machine_output_enabled;
    (void) world;
    *out = 0;
    return 0;
#endif
}

/**
 * GPU Aware Helper Functions
 */
static void* bench_alloc(size_t size);
static void  bench_free(void* ptr);
#if defined(ENABLE_CUDA) || defined(ENABLE_HIP)
static int   bench_gpu_init(void);   /* only called in GPU builds */
#endif
static void  bench_cleanup(void);
static void bench_memcpy_to_host(void* dst, const void* src, size_t size);
static void bench_memcpy_from_host(void* dst, const void* src, size_t size);
static void bench_sync(void);

#if defined(ENABLE_CUDA) || defined(ENABLE_HIP)
/* Fatal GPU error: abort the whole job once MPI is up so peers don't hang;
 * plain exit() before MPI_Init (bench_gpu_init runs first). */
static void gpu_fatal(void)
{
    int initialized = 0, finalized = 0;
    MPI_Initialized(&initialized);
    MPI_Finalized(&finalized);
    if (initialized && !finalized) {
        MPI_Abort(MPI_COMM_WORLD, 1);
    }
    exit(1);
}
#endif

#ifdef ENABLE_CUDA
static void check_cuda(cudaError_t rc, const char* msg)
{
    if (rc != cudaSuccess) {
        fprintf(stderr, "%s failed: %s\n", msg, cudaGetErrorString(rc));
        gpu_fatal();
    }
}
#endif

#ifdef ENABLE_HIP
static void check_hip(hipError_t rc, const char* msg)
{
    if (rc != hipSuccess) {
        fprintf(stderr, "%s failed: %s\n", msg, hipGetErrorString(rc));
        gpu_fatal();
    }
}
#endif

#if defined(ENABLE_CUDA) || defined(ENABLE_HIP)
/* Device selected by bench_gpu_init() and visible device count. */
static int bench_gpu_dev = -1;
static int bench_gpu_dev_count = 0;
/* LOCAL_RANK value bench_gpu_init() used; -1 if LOCAL_RANK was unset. */
static int bench_gpu_local_rank = -1;

static int bench_gpu_init(void)
{
#if defined(ENABLE_CUDA)
    int dev = 0;
    int dev_count = 0;
    char* s = getenv("LOCAL_RANK");

    check_cuda(cudaGetDeviceCount(&dev_count), "cudaGetDeviceCount");
    if (dev_count <= 0) {
        fprintf(stderr, "No CUDA devices found\n");
        return -1;
    }

    if (s != NULL) {
        bench_gpu_local_rank = atoi(s);
        dev = bench_gpu_local_rank % dev_count;
    }

    check_cuda(cudaSetDevice(dev), "cudaSetDevice");
    bench_gpu_dev = dev;
    bench_gpu_dev_count = dev_count;
    return 0;

#elif defined(ENABLE_HIP)
    int dev = 0;
    int dev_count = 0;
    char* s = getenv("LOCAL_RANK");

    check_hip(hipGetDeviceCount(&dev_count), "hipGetDeviceCount");
    if (dev_count <= 0) {
        fprintf(stderr, "No HIP devices found\n");
        return -1;
    }

    if (s != NULL) {
        bench_gpu_local_rank = atoi(s);
        dev = bench_gpu_local_rank % dev_count;
    }

    check_hip(hipSetDevice(dev), "hipSetDevice");
    bench_gpu_dev = dev;
    bench_gpu_dev_count = dev_count;
    return 0;
#endif
}
#endif /* ENABLE_CUDA || ENABLE_HIP */

static void* bench_alloc(size_t size)
{
    void* p = NULL;

#if defined(ENABLE_CUDA)
    check_cuda(cudaMalloc(&p, size), "cudaMalloc");
    check_cuda(cudaMemset(p, 0, size), "cudaMemset");
#elif defined(ENABLE_HIP)
    check_hip(hipMalloc(&p, size), "hipMalloc");
    check_hip(hipMemset(p, 0, size), "hipMemset");
#else
    p = malloc(size);
    if (p == NULL && size > 0) {
        perror("malloc");
        MPI_Abort(MPI_COMM_WORLD, 1);
    }
    if (p != NULL) memset(p, 0, size);
#endif

    return p;
}

static void bench_free(void* ptr)
{
    if (ptr == NULL) return;

#if defined(ENABLE_CUDA)
    check_cuda(cudaFree(ptr), "cudaFree");
#elif defined(ENABLE_HIP)
    check_hip(hipFree(ptr), "hipFree");
#else
    free(ptr);
#endif
}

static void bench_cleanup(void)
{
#if defined(ENABLE_CUDA)
    cudaDeviceSynchronize();
#elif defined(ENABLE_HIP)
    hipDeviceSynchronize();
#endif
}

static void bench_sync(void)
{
#if defined(ENABLE_CUDA)
    check_cuda(cudaDeviceSynchronize(), "cudaDeviceSynchronize");
#elif defined(ENABLE_HIP)
    check_hip(hipDeviceSynchronize(), "hipDeviceSynchronize");
#endif
}

static void bench_memcpy_to_host(void* dst, const void* src, size_t size)
{
#if defined(ENABLE_CUDA)
    check_cuda(cudaMemcpy(dst, src, size, cudaMemcpyDeviceToHost), "cudaMemcpy D2H");
#elif defined(ENABLE_HIP)
    check_hip(hipMemcpy(dst, src, size, hipMemcpyDeviceToHost), "hipMemcpy D2H");
#else
    memcpy(dst, src, size);
#endif
}

static void bench_memcpy_from_host(void* dst, const void* src, size_t size)
{
#if defined(ENABLE_CUDA)
    check_cuda(cudaMemcpy(dst, src, size, cudaMemcpyHostToDevice), "cudaMemcpy H2D");
#elif defined(ENABLE_HIP)
    check_hip(hipMemcpy(dst, src, size, hipMemcpyHostToDevice), "hipMemcpy H2D");
#else
    memcpy(dst, src, size);
#endif
}

/** Verification helper functions */
/*
 * Byte pattern for byte b of message k sent from src_rank to dst_rank.
 * Extends the report's P(r,k,b) = ((r*131 + k)*131 + b) mod 256 with the
 * destination rank, so a sender that puts peer A's data in peer B's slot
 * is detected.  Wider 32-bit mixing (then folded to 8 bits) also keeps
 * ranks 256 apart from producing identical patterns.
 */
static unsigned char pattern_byte(int src_rank, int dst_rank, int msg_idx, size_t byte_idx)
{
    unsigned int x = (unsigned int) src_rank;
    x = x * 131u + (unsigned int) dst_rank;
    x = x * 131u + (unsigned int) msg_idx;
    x = x * 131u + (unsigned int) byte_idx;
    x ^= x >> 16;
    x ^= x >> 8;
    return (unsigned char) (x & 0xffu);
}

/* Multi-peer send layout: slot j goes to dests[npeers - 1 - j]. */
static void init_send_buffer(char* buf, int rank, const int* dests, int npeers, int nmsgs, size_t nbytes)
{
    size_t total = 0;
    unsigned char* host;

    if (checked_mul3_size((size_t) npeers, (size_t) nmsgs, nbytes, &total) != 0) {
        abort_msg("Error: send-buffer staging size overflow");
    }
    if (total == 0) return;
    host = (unsigned char*) malloc(total);
    if (host == NULL) abort_app("malloc");

    for (int j = 0; j < npeers; ++j) {
        int dst = dests[npeers - 1 - j];
        for (int k = 0; k < nmsgs; ++k) {
            size_t base = ((size_t) j * (size_t) nmsgs + (size_t) k) * nbytes;
            for (size_t b = 0; b < nbytes; ++b) {
                host[base + b] = pattern_byte(rank, dst, k, b);
            }
        }
    }

    bench_memcpy_from_host(buf, host, total);
    bench_sync();
    free(host);
}

/*
 * Single-direction send layout: messages k at slot-0 offsets, all to dst.
 * Overwrites only slot 0 of the multi-peer layout, so callers must
 * re-run init_send_buffer() before the multi-peer tests.
 */
static void init_send_buffer_one_way(char* buf, int rank, int dst, int nmsgs, size_t nbytes)
{
    size_t total = 0;
    unsigned char* host;

    if (checked_mul_size((size_t) nmsgs, nbytes, &total) != 0) {
        abort_msg("Error: one-way send-buffer staging size overflow");
    }
    if (total == 0) return;
    host = (unsigned char*) malloc(total);
    if (host == NULL) abort_app("malloc");

    for (int k = 0; k < nmsgs; ++k) {
        for (size_t b = 0; b < nbytes; ++b) {
            host[(size_t) k * nbytes + b] = pattern_byte(rank, dst, k, b);
        }
    }

    bench_memcpy_from_host(buf, host, total);
    bench_sync();
    free(host);
}

/*
 * Fill the recv region expected to hold data from srcs[0..nslots-1] with
 * the bitwise complement of the expected pattern, so any byte the test
 * fails to deliver cannot pass verification by accident.
 */
static void poison_recv_buffer(char* buf, int rank, const int* srcs, int nslots, int nmsgs, size_t nbytes)
{
    size_t total = 0;
    unsigned char* host;

    if (checked_mul3_size((size_t) nslots, (size_t) nmsgs, nbytes, &total) != 0) {
        abort_msg("Error: recv-buffer poison size overflow");
    }
    if (total == 0) return;
    host = (unsigned char*) malloc(total);
    if (host == NULL) abort_app("malloc");

    for (int j = 0; j < nslots; ++j) {
        for (int k = 0; k < nmsgs; ++k) {
            size_t base = ((size_t) j * (size_t) nmsgs + (size_t) k) * nbytes;
            for (size_t b = 0; b < nbytes; ++b) {
                host[base + b] = (unsigned char) ~pattern_byte(srcs[j], rank, k, b);
            }
        }
    }

    bench_memcpy_from_host(buf, host, total);
    bench_sync();
    free(host);
}

/* Check recv slots 0..nslots-1: slot j must hold messages from srcs[j]. */
static void verify_recv_buffer(const char* test, char* buf, int rank, const int* srcs,
                               int nslots, int nmsgs, size_t nbytes)
{
    size_t total = 0;
    unsigned char* host;

    if (checked_mul3_size((size_t) nslots, (size_t) nmsgs, nbytes, &total) != 0) {
        abort_msg("Error: recv-buffer verification size overflow");
    }
    if (total == 0) return;
    host = (unsigned char*) malloc(total);
    if (host == NULL) abort_app("malloc");

    bench_memcpy_to_host(host, buf, total);
    bench_sync();

    for (int j = 0; j < nslots; ++j) {
        int src_rank = srcs[j];
        for (int k = 0; k < nmsgs; ++k) {
            size_t base = ((size_t) j * (size_t) nmsgs + (size_t) k) * nbytes;
            for (size_t b = 0; b < nbytes; ++b) {
                unsigned char expected = pattern_byte(src_rank, rank, k, b);
                if (host[base + b] != expected) {
                    fprintf(stderr,
                            "Verification failed (%s) on rank %d at recv_slot=%d msg=%d byte=%zu: got=%u expected=%u src=%d\n",
                            test, rank, j, k, b,
                            (unsigned int) host[base + b],
                            (unsigned int) expected,
                            src_rank);
                    free(host);
                    MPI_Abort(MPI_COMM_WORLD, 1);
                }
            }
        }
    }

    free(host);
}

/* constants */
const int magic_tag = 1;

/* configuration parameters - setable by command line arguments */
int npeers = 6;
int niters = 4096;
int nmsgs = 128;
int requested_nmsgs = 128;
size_t nbytes = 8;
size_t cache_size = (8 * 1024 * 1024 / sizeof(int));
int ppn = -1;
int machine_output = 0;
int verify = 0;
int debug = 0;
unsigned int selected_tests = test_all_mask;
unsigned int requested_tests = test_all_mask;
int memory_budget_mode = memory_budget_disabled;
size_t memory_budget_bytes = 0;
size_t selected_peak_bytes = 0;
/* globals */
int *send_peers;
int *recv_peers;
int *cache_buf;
char *send_buf;
char *recv_buf;
MPI_Request *reqs;

int rank = -1;
int world_size = -1;

static int detect_node_budget_info(int* local_size, int* node_has_rank0)
{
#if defined(MPI_VERSION) && MPI_VERSION >= 3
    MPI_Comm local_comm;
    int is_root = (rank == 0) ? 1 : 0;

    MPI_Comm_split_type(MPI_COMM_WORLD, MPI_COMM_TYPE_SHARED, rank, MPI_INFO_NULL, &local_comm);
    MPI_Comm_size(local_comm, local_size);
    MPI_Allreduce(&is_root, node_has_rank0, 1, MPI_INT, MPI_SUM, local_comm);
    MPI_Comm_free(&local_comm);
    if (*node_has_rank0 != 0) *node_has_rank0 = 1;
    return 0;
#elif defined(MPI_MAX_PROCESSOR_NAME)
    char my_host[MPI_MAX_PROCESSOR_NAME];
    char* all_hosts;
    int host_len = 0;
    int i;

    memset(my_host, 0, sizeof(my_host));
    MPI_Get_processor_name(my_host, &host_len);

    all_hosts = malloc((size_t) world_size * MPI_MAX_PROCESSOR_NAME);
    if (NULL == all_hosts) return -1;
    MPI_Allgather(my_host, MPI_MAX_PROCESSOR_NAME, MPI_CHAR,
                  all_hosts, MPI_MAX_PROCESSOR_NAME, MPI_CHAR, MPI_COMM_WORLD);

    *local_size = 0;
    *node_has_rank0 = 0;
    for (i = 0 ; i < world_size ; ++i) {
        if (0 == strcmp(my_host, all_hosts + (size_t) i * MPI_MAX_PROCESSOR_NAME)) {
            ++(*local_size);
            if (0 == i) *node_has_rank0 = 1;
        }
    }
    free(all_hosts);
    return 0;
#else
    (void) local_size;
    (void) node_has_rank0;
    return -1;
#endif
}

static void
cache_invalidate(void)
{
    /* Runs in all builds: flushes MPI's host-side state even when the
     * communication buffers are device-resident. -c 0 disables it. */
    int i;
    if (cache_size == 0) return;
    cache_buf[0] = 1;
    for (i = 1 ; i < cache_size ; ++i) {
        cache_buf[i] = cache_buf[i - 1];
    }
}


static inline double
timer(void)
{
    return MPI_Wtime();
}


void
display_result(const char *test, const double result)
{
    if (0 == rank) {
        if (machine_output) {
            printf("%.2f ", result);
        } else {
            printf("%10s: %.2f\n", test, result);
        }
    }
}


void
test_one_way(void)
{
    int i, k, nreqs;
    double tmp, total = 0;
    MPI_Comm comm;

    MPI_Barrier(MPI_COMM_WORLD);

    if (world_size % 2 == 1) {
        MPI_Comm_split(MPI_COMM_WORLD,
                       (rank == world_size - 1) ? MPI_UNDEFINED : 1,
                       rank, &comm);
    } else {
        MPI_Comm_dup(MPI_COMM_WORLD, &comm);
    }

    if (!(world_size % 2 == 1 && rank == (world_size - 1))) {
        if (rank < world_size / 2) {
            for (i = 0 ; i < niters ; ++i) {
                cache_invalidate();

                MPI_Barrier(comm);

                tmp = timer();
                nreqs = 0;
                for (k = 0 ; k < nmsgs ; ++k) {
                    MPI_Isend(send_buf + (nbytes * k),
                              nbytes, MPI_CHAR, rank + (world_size / 2), magic_tag, 
                              comm, &reqs[nreqs++]);
                }
                MPI_Waitall(nreqs, reqs, MPI_STATUSES_IGNORE);
                total += (timer() - tmp);
            }
        } else {
            for (i = 0 ; i < niters ; ++i) {
                cache_invalidate();

                MPI_Barrier(comm);

                tmp = timer();
                nreqs = 0;
                for (k = 0 ; k < nmsgs ; ++k) {
                    MPI_Irecv(recv_buf + (nbytes * k),
                              nbytes, MPI_CHAR, rank - (world_size / 2), magic_tag, 
                              comm, &reqs[nreqs++]);
                }
                MPI_Waitall(nreqs, reqs, MPI_STATUSES_IGNORE);
                total += (timer() - tmp);
            }
        }

        MPI_Allreduce(&total, &tmp, 1, MPI_DOUBLE, MPI_SUM, comm);
        display_result("single direction", (niters * nmsgs) / (tmp / world_size));

        MPI_Comm_free(&comm);
    }

    MPI_Barrier(MPI_COMM_WORLD);
}


void
test_same_direction(void)
{
    int i, j, k, nreqs;
    double tmp, total = 0;

    MPI_Barrier(MPI_COMM_WORLD);

    for (i = 0 ; i < niters ; ++i) {
        cache_invalidate();

        MPI_Barrier(MPI_COMM_WORLD);

        tmp = timer();
        for (j = 0 ; j < npeers ; ++j) {
            nreqs = 0;
            for (k = 0 ; k < nmsgs ; ++k) {
                MPI_Irecv(recv_buf + (nbytes * (k + j * nmsgs)),
                          nbytes, MPI_CHAR, recv_peers[j], magic_tag, 
                          MPI_COMM_WORLD, &reqs[nreqs++]);
            }
            for (k = 0 ; k < nmsgs ; ++k) {
                MPI_Isend(send_buf + (nbytes * (k + j * nmsgs)),
                          nbytes, MPI_CHAR, send_peers[npeers - j - 1], magic_tag, 
                          MPI_COMM_WORLD, &reqs[nreqs++]);
            }
            MPI_Waitall(nreqs, reqs, MPI_STATUSES_IGNORE);
        }
        total += (timer() - tmp);
    }

    MPI_Allreduce(&total, &tmp, 1, MPI_DOUBLE, MPI_SUM, MPI_COMM_WORLD);
    display_result("pair-based", (niters * npeers * nmsgs * 2) / (tmp / world_size));
}


void
test_prepost(void)
{
    int i, j, k, nreqs = 0;
    double tmp, total = 0;

    MPI_Barrier(MPI_COMM_WORLD);

    tmp = timer();
    for (j = 0 ; j < npeers ; ++j) {
        for (k = 0 ; k < nmsgs ; ++k) {
            MPI_Irecv(recv_buf + (nbytes * (k + j * nmsgs)),
                      nbytes, MPI_CHAR, recv_peers[j], magic_tag, 
                      MPI_COMM_WORLD, &reqs[nreqs++]);
        }
    }
    total += (timer() - tmp);

    for (i = 0 ; i < niters - 1 ; ++i) {
        cache_invalidate();

        MPI_Barrier(MPI_COMM_WORLD);

        tmp = timer();
        for (j = 0 ; j < npeers ; ++j) {
            for (k = 0 ; k < nmsgs ; ++k) {
                MPI_Isend(send_buf + (nbytes * (k + j * nmsgs)),
                          nbytes, MPI_CHAR, send_peers[npeers - j - 1], magic_tag, 
                          MPI_COMM_WORLD, &reqs[nreqs++]);
            }
        }
        MPI_Waitall(nreqs, reqs, MPI_STATUSES_IGNORE);
        nreqs = 0;
        for (j = 0 ; j < npeers ; ++j) {
            for (k = 0 ; k < nmsgs ; ++k) {
                MPI_Irecv(recv_buf + (nbytes * (k + j * nmsgs)),
                          nbytes, MPI_CHAR, recv_peers[j], magic_tag, 
                          MPI_COMM_WORLD, &reqs[nreqs++]);
            }
        }
        total += (timer() - tmp);
    }
    tmp = timer();
    for (j = 0 ; j < npeers ; ++j) {
        for (k = 0 ; k < nmsgs ; ++k) {
            MPI_Isend(send_buf + (nbytes * (k + j * nmsgs)),
                      nbytes, MPI_CHAR, send_peers[npeers - j - 1], magic_tag, 
                      MPI_COMM_WORLD, &reqs[nreqs++]);
        }
    }
    MPI_Waitall(nreqs, reqs, MPI_STATUSES_IGNORE);
    total += (timer() - tmp);

    MPI_Allreduce(&total, &tmp, 1, MPI_DOUBLE, MPI_SUM, MPI_COMM_WORLD);
    display_result("pre-post", (niters * npeers * nmsgs * 2) / (tmp / world_size));
}


void
test_allstart(void)
{
    int i, j, k, nreqs = 0;
    double tmp, total = 0;

    MPI_Barrier(MPI_COMM_WORLD);

    for (i = 0 ; i < niters ; ++i) {
        cache_invalidate();

        MPI_Barrier(MPI_COMM_WORLD);

        tmp = timer();
        nreqs = 0;
        for (j = 0 ; j < npeers ; ++j) {
            for (k = 0 ; k < nmsgs ; ++k) {
                MPI_Irecv(recv_buf + (nbytes * (k + j * nmsgs)),
                          nbytes, MPI_CHAR, recv_peers[j], magic_tag, 
                          MPI_COMM_WORLD, &reqs[nreqs++]);
            }
            for (k = 0 ; k < nmsgs ; ++k) {
                MPI_Isend(send_buf + (nbytes * (k + j * nmsgs)),
                          nbytes, MPI_CHAR, send_peers[npeers - j - 1], magic_tag, 
                          MPI_COMM_WORLD, &reqs[nreqs++]);
            }
        }
        MPI_Waitall(nreqs, reqs, MPI_STATUSES_IGNORE);
        total += (timer() - tmp);
    }

    MPI_Allreduce(&total, &tmp, 1, MPI_DOUBLE, MPI_SUM, MPI_COMM_WORLD);
    display_result("all-start", (niters * npeers * nmsgs * 2) / (tmp / world_size));
}


void
usage(void)
{
    fprintf(stderr, "Usage: msgrate -n <ppn> [OPTION]...\n\n");
    fprintf(stderr, "  -h           Display this help message and exit\n");
    fprintf(stderr, "  -p <num>     Number of peers used in communication\n");
    fprintf(stderr, "  -i <num>     Number of iterations per test\n");
    fprintf(stderr, "  -m <num>     Number of messages per peer per iteration\n");
    fprintf(stderr, "  -s <size>    Number of bytes per message\n");
    fprintf(stderr, "  -c <size>    Cache size in bytes\n");
    fprintf(stderr, "  -n <ppn>     Number of procs per node\n");
    fprintf(stderr, "  -t <list>    Comma-separated tests: single-direction,pair-based,\n");
    fprintf(stderr, "               pre-post,all-start, or all\n");
    fprintf(stderr, "  -B <bytes>   Per-node benchmark-controlled memory budget in bytes\n");
    fprintf(stderr, "               (with -B/--memory-budget, -m becomes an upper bound)\n");
    fprintf(stderr, "  -o           Format output to be machine readable\n");
    fprintf(stderr, "  -v           Verify message contents\n");
    fprintf(stderr, "  --debug      GPU builds: print per-rank host/device mapping\n");
    fprintf(stderr, "  --tests <list>          Long form of -t\n");
    fprintf(stderr, "  --memory-budget <bytes> Long form of -B\n");
    fprintf(stderr, "\nReport bugs to <mdosanj@sandia.gov>\n");
}


int
main(int argc, char *argv[])
{
    int start_err = 0;
    int budget_err = 0;
    int local_size = 1;
    int node_has_rank0 = 0;
    int local_selected_nmsgs = 0;
    int global_selected_nmsgs = 0;
    int buffer_slots = 0;
    int request_slots = 0;
    int run_single;
    int run_pair;
    int run_prepost;
    int run_allstart;
    int run_multi;
    int i;
    struct linear_bytes rank_line = { 0, 0 };
    struct linear_bytes node_line = { 0, 0 };
    size_t cache_bytes = 0;
    size_t root_debug_bytes = 0;
    size_t local_peak_one = 0;
    size_t global_peak_one = 0;
    size_t local_selected_peak = 0;
    unsigned long long peak_tmp = 0;
    unsigned long long peak_result = 0;


    #if defined(ENABLE_CUDA) || defined(ENABLE_HIP)
    if (bench_gpu_init() != 0) {
        exit(1);
    }
    #endif

    MPI_Init(&argc, &argv);
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &world_size);

    /* root handles arguments and bcasts answers */
    if (0 == rank) {
        int ch;
        size_t cache_bytes_arg = cache_size * sizeof(int);
        static const struct option long_opts[] = {
            { "debug", no_argument, NULL, 'D' },
            { "tests", required_argument, NULL, 't' },
            { "memory-budget", required_argument, NULL, 'B' },
            { NULL, 0, NULL, 0 }
        };
        while (start_err != 1 &&
               (ch = getopt_long(argc, argv, "p:i:m:s:c:n:t:B:ovh",
                                 long_opts, NULL)) != -1) {
            switch (ch) {
            case 'p':
                if (parse_nonnegative_int_arg("-p", optarg, &npeers) != 0) start_err = 1;
                break;
            case 'i':
                if (parse_nonnegative_int_arg("-i", optarg, &niters) != 0) start_err = 1;
                break;
            case 'm':
                if (parse_nonnegative_int_arg("-m", optarg, &requested_nmsgs) != 0) {
                    start_err = 1;
                } else {
                    nmsgs = requested_nmsgs;
                }
                break;
            case 's':
                if (parse_size_arg("-s", optarg, 1, &nbytes) != 0) start_err = 1;
                break;
            case 'c':
                if (parse_size_arg("-c", optarg, 1, &cache_bytes_arg) != 0) {
                    start_err = 1;
                } else {
                    cache_size = cache_bytes_arg / sizeof(int);
                }
                break;
            case 'n':
                if (parse_nonnegative_int_arg("-n", optarg, &ppn) != 0) start_err = 1;
                break;
            case 't':
                if (parse_test_selection(optarg, &requested_tests) != 0) {
                    start_err = 1;
                } else {
                    selected_tests = requested_tests;
                }
                break;
            case 'B':
                if (parse_size_arg("--memory-budget", optarg, 0, &memory_budget_bytes) != 0) {
                    start_err = 1;
                } else {
                    memory_budget_mode = memory_budget_per_node;
                }
                break;
            case 'o':
                machine_output = 1;
                break;
            case 'v':
                verify = 1;
                break;
            case 'D':
                debug = 1;
                break;
            case 'h':
            case '?':
            default:
                start_err = 1;
                usage();
            }
        }

        /* sanity check */
        if (start_err != 1) {
            if (world_size < 3) {
                fprintf(stderr, "Error: At least three processes are required\n");
                start_err = 1;
            } else if (ppn < 1) {
                fprintf(stderr, "Error: must specify process per node (-n #)\n");
                start_err = 1;
            } else if (has_multi_peer_test(selected_tests) && world_size <= npeers) {
                fprintf(stderr, "Error: job size (%d) <= number of peers (%d)\n",
                        world_size, npeers);
                start_err = 1;
            } else if (has_multi_peer_test(selected_tests) && world_size / ppn <= npeers) {
                fprintf(stderr, "Error: node count <= number of peers\n");
                start_err = 1;
            } else if (memory_budget_mode != memory_budget_disabled && requested_nmsgs < 1) {
                fprintf(stderr, "Error: memory-budget mode requires -m >= 1\n");
                start_err = 1;
            }
        }
    }

    /* broadcast results */
    MPI_Bcast(&start_err, 1, MPI_INT, 0, MPI_COMM_WORLD);
    if (0 != start_err) {
        MPI_Finalize();
        exit(1);
    }
    MPI_Bcast(&npeers, 1, MPI_INT, 0, MPI_COMM_WORLD);
    MPI_Bcast(&niters, 1, MPI_INT, 0, MPI_COMM_WORLD);
    MPI_Bcast(&requested_nmsgs, 1, MPI_INT, 0, MPI_COMM_WORLD);
    /* size_t globals: broadcast their full width, not as 4-byte MPI_INT */
    MPI_Bcast(&nbytes, sizeof(nbytes), MPI_BYTE, 0, MPI_COMM_WORLD);
    MPI_Bcast(&cache_size, sizeof(cache_size), MPI_BYTE, 0, MPI_COMM_WORLD);
    MPI_Bcast(&ppn, 1, MPI_INT, 0, MPI_COMM_WORLD);
    MPI_Bcast(&selected_tests, sizeof(selected_tests), MPI_BYTE, 0, MPI_COMM_WORLD);
    MPI_Bcast(&machine_output, 1, MPI_INT, 0, MPI_COMM_WORLD);
    MPI_Bcast(&verify, 1, MPI_INT, 0, MPI_COMM_WORLD);
    MPI_Bcast(&debug, 1, MPI_INT, 0, MPI_COMM_WORLD);
    MPI_Bcast(&memory_budget_mode, 1, MPI_INT, 0, MPI_COMM_WORLD);
    MPI_Bcast(&memory_budget_bytes, sizeof(memory_budget_bytes), MPI_BYTE, 0, MPI_COMM_WORLD);
    requested_tests = selected_tests;
    nmsgs = requested_nmsgs;
    run_single = (selected_tests & test_single_direction) != 0;
    run_pair = (selected_tests & test_pair_based) != 0;
    run_prepost = (selected_tests & test_pre_post) != 0;
    run_allstart = (selected_tests & test_all_start) != 0;
    run_multi = has_multi_peer_test(selected_tests);
    buffer_slots = selected_buffer_slots(selected_tests, npeers);
    request_slots = selected_request_slots_per_message(selected_tests, npeers);

    if (checked_mul_size(cache_size, sizeof(int), &cache_bytes) != 0) budget_err = 1;
    if (!budget_err && memory_budget_mode != memory_budget_disabled) {
        if (detect_node_budget_info(&local_size, &node_has_rank0) != 0) budget_err = 1;
        if (!budget_err && build_rank_memory_line(selected_tests, npeers, cache_bytes, nbytes,
                                                  verify, &rank_line) != 0) {
            budget_err = 1;
        }
        if (!budget_err && scale_memory_line(&rank_line, local_size, &node_line) != 0) budget_err = 1;
        if (!budget_err && root_debug_peak_bytes(debug, machine_output, world_size, &root_debug_bytes) != 0) {
            budget_err = 1;
        }
        if (!budget_err && !node_has_rank0) root_debug_bytes = 0;
        if (!budget_err && peak_memory_bytes(&node_line, root_debug_bytes, 1, &local_peak_one) != 0) {
            budget_err = 1;
        }
        if (!budget_err && max_messages_within_budget(&node_line, root_debug_bytes,
                                                       memory_budget_bytes, requested_nmsgs,
                                                       &local_selected_nmsgs) != 0) {
            budget_err = 1;
        }
    }

    MPI_Allreduce(&budget_err, &start_err, 1, MPI_INT, MPI_MAX, MPI_COMM_WORLD);
    if (0 != start_err) {
        if (0 == rank) {
            fprintf(stderr, "Error: could not evaluate the memory budget; node placement detection or size calculations overflowed\n");
        }
        MPI_Finalize();
        exit(1);
    }

    if (memory_budget_mode != memory_budget_disabled) {
        MPI_Allreduce(&local_selected_nmsgs, &global_selected_nmsgs, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
        peak_tmp = (unsigned long long) local_peak_one;
        MPI_Allreduce(&peak_tmp, &peak_result, 1, MPI_UNSIGNED_LONG_LONG, MPI_MAX, MPI_COMM_WORLD);
        global_peak_one = (size_t) peak_result;
        if (global_selected_nmsgs < 1) {
            if (0 == rank) {
                fprintf(stderr,
                        "Error: memory budget %zu bytes per node cannot accommodate the minimum valid workload of 1 message per peer per iteration\n",
                        memory_budget_bytes);
                fprintf(stderr,
                        "       Estimated peak benchmark-controlled memory is %zu bytes per node for that minimum workload; MPI/runtime overhead is excluded\n",
                        global_peak_one);
            }
            MPI_Finalize();
            exit(1);
        }
        nmsgs = global_selected_nmsgs;
        if (peak_memory_bytes(&node_line, root_debug_bytes, nmsgs, &local_selected_peak) != 0) {
            if (0 == rank) fprintf(stderr, "Error: selected message count overflowed memory estimation\n");
            MPI_Finalize();
            exit(1);
        }
        peak_tmp = (unsigned long long) local_selected_peak;
        MPI_Allreduce(&peak_tmp, &peak_result, 1, MPI_UNSIGNED_LONG_LONG, MPI_MAX, MPI_COMM_WORLD);
        selected_peak_bytes = (size_t) peak_result;
    }

    if (0 == rank) {
        if (!machine_output) {
            printf("job size:   %d\n", world_size);
            printf("npeers:     %d\n", npeers);
            printf("niters:     %d\n", niters);
            if (memory_budget_mode == memory_budget_disabled) {
                printf("nmsgs:      %d\n", nmsgs);
            } else {
                printf("nmsgs requested: %d\n", requested_nmsgs);
                printf("nmsgs effective: %d\n", nmsgs);
            }
            printf("nbytes:     %zu\n", nbytes);
            printf("cache size: %zu\n", cache_bytes);
            printf("ppn:        %d\n", ppn);
            if (memory_budget_mode != memory_budget_disabled) {
                printf("memory budget: %zu bytes per node\n", memory_budget_bytes);
                printf("estimated peak: %zu bytes per node (benchmark-controlled only; excludes MPI/runtime overhead)\n",
                       selected_peak_bytes);
            }
#if defined(ENABLE_CUDA)
            printf("backend:    CUDA\n");
            printf("gpu device: %d of %d (rank 0, LOCAL_RANK mod devices)\n",
                   bench_gpu_dev, bench_gpu_dev_count);
#elif defined(ENABLE_HIP)
            printf("backend:    HIP\n");
            printf("gpu device: %d of %d (rank 0, LOCAL_RANK mod devices)\n",
                   bench_gpu_dev, bench_gpu_dev_count);
#endif
        } else {
            printf("%d %d %d %d %zu %zu %d ",
                   world_size, npeers, niters, nmsgs, nbytes,
                   cache_bytes, ppn);
        }
    }

#if defined(ENABLE_CUDA) || defined(ENABLE_HIP)
    /* --debug: per-rank host / LOCAL_RANK / device map (collective on all ranks). */
    if (debug && !machine_output) {
        char host[debug_hostlen];
        int info[3] = { bench_gpu_local_rank, bench_gpu_dev, bench_gpu_dev_count };
        char *all_hosts = NULL;
        int *all_info = NULL;
        size_t all_host_bytes = 0;
        size_t all_info_bytes = 0;

        memset(host, 0, sizeof(host));
        if (gethostname(host, debug_hostlen - 1) != 0) strcpy(host, "unknown");

        if (0 == rank) {
            if (checked_mul_size((size_t) world_size, (size_t) debug_hostlen, &all_host_bytes) != 0 ||
                checked_mul_size((size_t) world_size, 3 * sizeof(int), &all_info_bytes) != 0) {
                abort_msg("Error: debug mapping size overflow");
            }
            all_hosts = malloc(all_host_bytes);
            all_info = malloc(all_info_bytes);
            if (NULL == all_hosts || NULL == all_info) abort_app("malloc");
        }
        MPI_Gather(host, debug_hostlen, MPI_CHAR, all_hosts, debug_hostlen, MPI_CHAR, 0, MPI_COMM_WORLD);
        MPI_Gather(info, 3, MPI_INT, all_info, 3, MPI_INT, 0, MPI_COMM_WORLD);

        if (0 == rank) {
            int unset = 0;
            for (i = 0 ; i < world_size ; ++i) {
                int lr = all_info[3 * i];
                if (lr < 0) {
                    ++unset;
                    printf("gpu map:    rank %d host %s LOCAL_RANK unset device %d of %d\n",
                           i, all_hosts + (size_t) i * debug_hostlen,
                           all_info[3 * i + 1], all_info[3 * i + 2]);
                } else {
                    printf("gpu map:    rank %d host %s LOCAL_RANK %d device %d of %d\n",
                           i, all_hosts + (size_t) i * debug_hostlen, lr,
                           all_info[3 * i + 1], all_info[3 * i + 2]);
                }
            }
            if (unset > 0) {
                fprintf(stderr, "Warning: LOCAL_RANK unset on %d of %d ranks; "
                        "those ranks defaulted to device 0\n", unset, world_size);
            }
            free(all_hosts);
            free(all_info);
        }
    }
#endif

    size_t buffer_size = 0;
    size_t req_count = 0;
    size_t req_bytes = 0;

    if (checked_mul3_size((size_t) buffer_slots, (size_t) nmsgs, nbytes, &buffer_size) != 0 ||
        checked_mul_size((size_t) request_slots, (size_t) nmsgs, &req_count) != 0 ||
        checked_mul_size(req_count, sizeof(MPI_Request), &req_bytes) != 0) {
        if (0 == rank) {
            fprintf(stderr, "Error: benchmark allocation size overflow for the selected message count\n");
        }
        MPI_Finalize();
        exit(1);
    }

    /* allocate buffers */
    send_peers = NULL;
    recv_peers = NULL;
    if (run_multi) {
        send_peers = malloc(sizeof(int) * npeers);
        if (NULL == send_peers) abort_app("malloc");
        recv_peers = malloc(sizeof(int) * npeers);
        if (NULL == recv_peers) abort_app("malloc");
    }
    cache_buf = malloc(sizeof(int) * cache_size);
    if (NULL == cache_buf && cache_size > 0) abort_app("malloc");
    /* Call the functions so we can determine where to allocate.*/
    send_buf = (char*) bench_alloc(buffer_size);
    recv_buf = (char*) bench_alloc(buffer_size);
    reqs = malloc(req_bytes);
    if (NULL == reqs && req_bytes > 0) abort_app("malloc");

    /* calculate peers */
    if (run_multi) {
        for (i = 0 ; i < npeers ; ++i) {
            if (i < npeers / 2) {
                send_peers[i] = (rank + world_size + ((i - npeers / 2) * ppn)) % world_size;
            } else {
                send_peers[i] = (rank + world_size + ((i - npeers / 2 + 1) * ppn)) % world_size;
            }
        }
        if (npeers % 2 == 0) {
            /* even */
            for (i = 0 ; i < npeers ; ++i) {
                if (i < npeers / 2) {
                    recv_peers[i] = (rank + world_size + ((i - npeers / 2) *ppn)) % world_size;
                } else {
                    recv_peers[i] = (rank + world_size + ((i - npeers / 2 + 1) * ppn)) % world_size;
                }
            }
        } else {
            /* odd */
            for (i = 0 ; i < npeers ; ++i) {
                if (i < npeers / 2 + 1) {
                    recv_peers[i] = (rank + world_size + ((i - npeers / 2 - 1) * ppn)) % world_size;
                } else {
                    recv_peers[i] = (rank + world_size + ((i - npeers / 2) * ppn)) % world_size;
                }
            }
        }
    }

    /* BWB: FIX ME: trash the free lists / malloc here */

    /* sync, although tests will do this on their own (in theory) */
    MPI_Barrier(MPI_COMM_WORLD);

    /*
     * run tests.  With -v, each selected test is checked independently:
     * before it, the send buffer is filled with the expected pattern and the
     * recv buffer with its complement; after it, every received byte is
     * checked.  All of this happens outside the timed regions.
     */
    {
        int multi_verify_initialized = 0;

        if (run_single) {
            if (verify) {
                /* single direction: lower half sends to rank + N/2 using slot 0 */
                int half = world_size / 2;
                int in_test = !(world_size % 2 == 1 && rank == world_size - 1);
                if (in_test && rank < half) {
                    init_send_buffer_one_way(send_buf, rank, rank + half, nmsgs, nbytes);
                } else if (in_test) {
                    int src = rank - half;
                    poison_recv_buffer(recv_buf, rank, &src, 1, nmsgs, nbytes);
                }
            }
            test_one_way();
            if (verify) {
                int half = world_size / 2;
                int in_test = !(world_size % 2 == 1 && rank == world_size - 1);
                if (in_test && rank >= half) {
                    int src = rank - half;
                    verify_recv_buffer("single direction", recv_buf, rank, &src, 1, nmsgs, nbytes);
                }
            }
        }

        if (run_pair) {
            if (verify && !multi_verify_initialized) {
                init_send_buffer(send_buf, rank, send_peers, npeers, nmsgs, nbytes);
                poison_recv_buffer(recv_buf, rank, recv_peers, npeers, nmsgs, nbytes);
                multi_verify_initialized = 1;
            }
            test_same_direction();
            if (verify) {
                verify_recv_buffer("pair-based", recv_buf, rank, recv_peers, npeers, nmsgs, nbytes);
                if (run_prepost || run_allstart) {
                    poison_recv_buffer(recv_buf, rank, recv_peers, npeers, nmsgs, nbytes);
                }
            }
        }

        if (run_prepost) {
            if (verify && !multi_verify_initialized) {
                init_send_buffer(send_buf, rank, send_peers, npeers, nmsgs, nbytes);
                poison_recv_buffer(recv_buf, rank, recv_peers, npeers, nmsgs, nbytes);
                multi_verify_initialized = 1;
            }
            test_prepost();
            if (verify) {
                verify_recv_buffer("pre-post", recv_buf, rank, recv_peers, npeers, nmsgs, nbytes);
                if (run_allstart) {
                    poison_recv_buffer(recv_buf, rank, recv_peers, npeers, nmsgs, nbytes);
                }
            }
        }

        if (run_allstart) {
            if (verify && !multi_verify_initialized) {
                init_send_buffer(send_buf, rank, send_peers, npeers, nmsgs, nbytes);
                poison_recv_buffer(recv_buf, rank, recv_peers, npeers, nmsgs, nbytes);
                multi_verify_initialized = 1;
            }
            test_allstart();
            if (verify) {
                verify_recv_buffer("all-start", recv_buf, rank, recv_peers, npeers, nmsgs, nbytes);
            }
        }
    }

    if (rank == 0 && machine_output) {
        printf("\n");
        if (memory_budget_mode != memory_budget_disabled) {
            printf("# memory_budget scope=per-node requested_nmsgs=%d effective_nmsgs=%d budget_bytes=%zu estimated_peak_bytes=%zu note=benchmark-controlled-only-excludes-mpi-runtime-overhead\n",
                   requested_nmsgs, nmsgs, memory_budget_bytes, selected_peak_bytes);
        }
    }

    if (verify) {
        /* any mismatch has already called MPI_Abort; reaching here means all ranks passed */
        MPI_Barrier(MPI_COMM_WORLD);
        if (rank == 0) printf("verification: PASSED\n");
    }

    // Clean-up
    free(send_peers);
    free(recv_peers);
    free(cache_buf);
    free(reqs);
    bench_free(send_buf);
    bench_free(recv_buf);
    bench_cleanup();

    /* done */
    MPI_Finalize();
    return 0;
}
