/* SPDX-License-Identifier: Apache-2.0 */

#include <stddef.h>
#include <stdint.h>

#include <zephyr/arch/riscv/exception.h>
#include <zephyr/fatal.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/util.h>

#define SHMEM_LOG_ADDR 0x6e401000UL
#define SHMEM_LOG_MAGIC 0x474f4c5aU
#define SHMEM_LOG_DATA_SIZE (64U * 1024U)
#define SHMEM_CRASH_ADDR 0x6e411100UL
#define SHMEM_CRASH_MAGIC 0x48535243U /* "CRSH" in memory */
#define SHMEM_CRASH_VERSION 2U
#define SHMEM_CRASH_LOG_SIZE 3584U
#define SHMEM_CRASH_SIZE 3840U

struct shmem_log_status {
	uint32_t magic;
	uint32_t version;
	uint32_t header_size;
	uint32_t data_size;
	uint32_t boot_id;
	uint32_t hart_id;
	uint64_t write_seq;
	uint64_t write_seq_inverse;
	uint8_t reserved[24];
	uint8_t data[SHMEM_LOG_DATA_SIZE];
};

struct shmem_crash {
	uint32_t magic;
	uint32_t version;
	uint32_t record_size;
	uint32_t crc32;
	uint32_t boot_id;
	uint32_t reason;
	uint32_t hart_id;
	uint32_t log_tail_size;
	uint64_t log_write_seq;
	uint64_t mcause;
	uint64_t mtval;
	uint64_t mepc;
	uint64_t mstatus;
	uint64_t ra;
	uint64_t sp;
	uint64_t a[8];
	uint64_t t[7];
	uint8_t reserved1[48];
	uint8_t log_tail[SHMEM_CRASH_LOG_SIZE];
};

BUILD_ASSERT(sizeof(struct shmem_crash) == SHMEM_CRASH_SIZE);

static volatile const struct shmem_log_status *const shared_log =
	(volatile const struct shmem_log_status *)SHMEM_LOG_ADDR;
static volatile struct shmem_crash *const shared_crash =
	(volatile struct shmem_crash *)SHMEM_CRASH_ADDR;

static uint32_t crc32_update(uint32_t crc, const volatile uint8_t *data,
			     size_t length)
{
	for (size_t i = 0; i < length; i++) {
		crc ^= data[i];
		for (unsigned int bit = 0; bit < 8; bit++) {
			crc = (crc >> 1) ^ (0xedb88320U &
					      (0U - (crc & 1U)));
		}
	}

	return crc;
}

static uint32_t crash_crc32(const volatile struct shmem_crash *crash)
{
	const volatile uint8_t *bytes = (const volatile uint8_t *)crash;
	uint32_t crc = UINT32_MAX;

	crc = crc32_update(crc, bytes + offsetof(struct shmem_crash, version),
			   offsetof(struct shmem_crash, crc32) -
			   offsetof(struct shmem_crash, version));
	crc = crc32_update(crc, bytes + offsetof(struct shmem_crash, boot_id),
			   sizeof(*crash) -
			   offsetof(struct shmem_crash, boot_id));
	return ~crc;
}

static uint64_t read_mcause(void)
{
	uint64_t value;

	__asm__ volatile ("csrr %0, mcause" : "=r" (value));
	return value;
}

static uint64_t read_mtval(void)
{
	uint64_t value;

	__asm__ volatile ("csrr %0, mtval" : "=r" (value));
	return value;
}

static uint64_t read_hart_id(void)
{
	uint64_t value;

	__asm__ volatile ("csrr %0, mhartid" : "=r" (value));
	return value;
}

void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	uint64_t log_write_seq = 0;
	uint32_t log_tail_size = 0;

	LOG_PANIC();
	shared_crash->magic = 0;
	barrier_dmem_fence_full();

	shared_crash->version = SHMEM_CRASH_VERSION;
	shared_crash->record_size = sizeof(*shared_crash);
	shared_crash->boot_id = shared_log->magic == SHMEM_LOG_MAGIC ?
		shared_log->boot_id : 0;
	shared_crash->reason = reason;
	shared_crash->hart_id = (uint32_t)read_hart_id();
	if (shared_log->magic == SHMEM_LOG_MAGIC &&
	    shared_log->data_size == SHMEM_LOG_DATA_SIZE &&
	    shared_log->write_seq_inverse == ~shared_log->write_seq) {
		log_write_seq = shared_log->write_seq;
		log_tail_size = MIN(log_write_seq, SHMEM_CRASH_LOG_SIZE);
	}
	shared_crash->log_tail_size = log_tail_size;
	shared_crash->log_write_seq = log_write_seq;
	shared_crash->mcause = read_mcause();
	shared_crash->mtval = read_mtval();
	shared_crash->mepc = esf != NULL ? esf->mepc : 0;
	shared_crash->mstatus = esf != NULL ? esf->mstatus : 0;
	shared_crash->ra = esf != NULL ? esf->ra : 0;
	shared_crash->sp = esf != NULL ? (uintptr_t)esf + sizeof(*esf) : 0;

	if (esf != NULL) {
		const uint64_t a[] = { esf->a0, esf->a1, esf->a2, esf->a3,
				       esf->a4, esf->a5, esf->a6, esf->a7 };
		const uint64_t t[] = { esf->t0, esf->t1, esf->t2, esf->t3,
				       esf->t4, esf->t5, esf->t6 };

		for (size_t i = 0; i < ARRAY_SIZE(a); i++) {
			shared_crash->a[i] = a[i];
		}
		for (size_t i = 0; i < ARRAY_SIZE(t); i++) {
			shared_crash->t[i] = t[i];
		}
	} else {
		for (size_t i = 0; i < ARRAY_SIZE(shared_crash->a); i++) {
			shared_crash->a[i] = 0;
		}
		for (size_t i = 0; i < ARRAY_SIZE(shared_crash->t); i++) {
			shared_crash->t[i] = 0;
		}
	}

	for (size_t i = 0; i < sizeof(shared_crash->reserved1); i++) {
		shared_crash->reserved1[i] = 0;
	}
	for (size_t i = 0; i < log_tail_size; i++) {
		uint64_t sequence = log_write_seq - log_tail_size + i;

		shared_crash->log_tail[i] =
			shared_log->data[sequence % SHMEM_LOG_DATA_SIZE];
	}
	for (size_t i = log_tail_size; i < SHMEM_CRASH_LOG_SIZE; i++) {
		shared_crash->log_tail[i] = 0;
	}
	shared_crash->crc32 = crash_crc32(shared_crash);
	barrier_dmem_fence_full();
	shared_crash->magic = SHMEM_CRASH_MAGIC;
	barrier_dmem_fence_full();

	if (reason != K_ERR_KERNEL_PANIC) {
		return;
	}

	__asm__ volatile ("csrci mstatus, 8\n"
			  "csrw mie, zero" ::: "memory");
	for (;;) {
		__asm__ volatile ("wfi");
	}
}
