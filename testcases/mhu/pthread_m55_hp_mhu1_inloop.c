/* Copyright (C) 2026 Alif Semiconductor - All Rights Reserved.
 * A32 Linux pthread in-loop for M55-HP MHU1.
 *
 * Pair with alif/samples/drivers/ipm/ipm_arm_mhu_doorbell HP_INLOOP + CONFIG_USE_MHU1 on rtss_hp.
 * Request:  0x027ddc00 and 0x027dde00
 * response: 0x027ddd00 and 0x027ddf00
 * Endpoints: txdb1 / rxdb1
 */
#include <stdint.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <pthread.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <dirent.h>
#include <time.h>

void *send_thread(void *);
void *recv_thread(void *);

struct rpmsg_endpoint_info {
	char name[32];
	uint32_t src;
	uint32_t dst;
};

struct shared_msg {
	uint32_t magic;
	uint32_t msg_id;
	uint32_t data_len;
	uint8_t  data[240];
	uint32_t checksum;
};

#define ITERATIONS              10
#define PAYLOAD_LEN             16u
#define MAX_PAYLOAD             240u
#define RX_TIMEOUT_MS           5000
#define MAGIC_A32               0xA32F055Eu
#define MAGIC_HE                0xF055EA32u
#define REQ0_ADDR               0x027ddc00u
#define REQ1_ADDR               0x027dde00u
#define RSP0_ADDR               0x027ddd00u
#define RSP1_ADDR               0x027ddf00u
#define SRAM_PAGE_BASE          0x027dd000u
#define RPMSG_CREATE_EPT_IOCTL  _IOW(0xb5, 0x1, struct rpmsg_endpoint_info)
#define RPMSG_DESTROY_EPT_IOCTL _IO(0xb5, 0x2)
#define RPMSG_CTRL0_DEV         "/dev/rpmsg_ctrl0"

struct rpmsg_endpoint_info ept_tx_info = {"txdb1", 0xFFFFFFFF, 0xFFFFFFFF};
struct rpmsg_endpoint_info ept_rx_info = {"rxdb1", 0xFFFFFFFF, 0xFFFFFFFF};

int fd_ctrl = -1;
int fd_tx = -1;
int fd_rx = -1;
int mem_fd = -1;
void *sram_base = MAP_FAILED;

volatile sig_atomic_t stop_flag = 0;

static pthread_mutex_t iter_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t iter_done = PTHREAD_COND_INITIALIZER;
static int completed_iter = -1;
static struct timespec iter_start_time;
static int pass_count;
static int fail_count;
static int rtt_samples;
static double rtt_sum;
static double rtt_min;
static double rtt_max;

static double elapsed_ms(const struct timespec *start,
			 const struct timespec *end)
{
	return ((end->tv_sec - start->tv_sec) * 1000.0) +
	       ((end->tv_nsec - start->tv_nsec) / 1000000.0);
}

static void record_pass_rtt(double rtt_ms)
{
	if (rtt_samples == 0 || rtt_ms < rtt_min) {
		rtt_min = rtt_ms;
	}
	if (rtt_samples == 0 || rtt_ms > rtt_max) {
		rtt_max = rtt_ms;
	}
	rtt_sum += rtt_ms;
	rtt_samples++;
	pass_count++;
}

static void print_summary(void)
{
	double avg_rtt = (rtt_samples > 0) ? (rtt_sum / (double)rtt_samples) : 0.0;
	double min_rtt = (rtt_samples > 0) ? rtt_min : 0.0;
	double max_rtt = (rtt_samples > 0) ? rtt_max : 0.0;

	printf("\n==========================================\n");
	printf("Test Summary\n");
	printf("==========================================\n");
	printf("Total iterations : %d\n", ITERATIONS);
	printf("Passed           : %d\n", pass_count);
	printf("Failed           : %d\n", fail_count);
	printf("Average RTT      : %.3f ms\n", avg_rtt);
	printf("Minimum RTT      : %.3f ms\n", min_rtt);
	printf("Maximum RTT      : %.3f ms\n", max_rtt);
	printf("==========================================\n");
}

static void mark_iteration_done(int iter)
{
	pthread_mutex_lock(&iter_lock);
	completed_iter = iter;
	pthread_cond_broadcast(&iter_done);
	pthread_mutex_unlock(&iter_lock);
}

static void wait_iteration_done(int iter)
{
	pthread_mutex_lock(&iter_lock);
	while (completed_iter < iter && !stop_flag) {
		struct timespec ts;

		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_nsec += 100000000L;
		if (ts.tv_nsec >= 1000000000L) {
			ts.tv_sec++;
			ts.tv_nsec -= 1000000000L;
		}
		pthread_cond_timedwait(&iter_done, &iter_lock, &ts);
	}
	pthread_mutex_unlock(&iter_lock);
}

static uint32_t calc_checksum(const uint8_t *buf, uint32_t len)
{
	uint32_t sum = 0;
	uint32_t i;

	for (i = 0; i < len; i++) {
		sum += buf[i];
	}
	return sum;
}

static volatile struct shared_msg *msg_at(uint32_t addr)
{
	return (volatile struct shared_msg *)((char *)sram_base + (addr - SRAM_PAGE_BASE));
}

static void fill_request(uint32_t addr, int iter)
{
	volatile struct shared_msg *tx_msg = msg_at(addr);
	uint32_t j;

	memset((void *)tx_msg, 0, sizeof(*tx_msg));
	tx_msg->magic = MAGIC_A32;
	tx_msg->msg_id = (uint32_t)iter;
	tx_msg->data_len = PAYLOAD_LEN;
	for (j = 0; j < PAYLOAD_LEN; j++) {
		tx_msg->data[j] = (uint8_t)(iter + j);
	}
	tx_msg->checksum = calc_checksum((const uint8_t *)tx_msg->data, PAYLOAD_LEN);
	__sync_synchronize();
}

static int check_response(uint32_t addr, int iter)
{
	volatile struct shared_msg *rx_msg = msg_at(addr);
	uint8_t xor_key = (uint8_t)(iter + 0x42);
	uint32_t j;
	uint32_t cksum;

	__sync_synchronize();

	if (rx_msg->magic != MAGIC_HE) {
		printf("ERROR: invalid response magic 0x%08x at 0x%08x\n",
		       rx_msg->magic, addr);
		return -1;
	}
	if (rx_msg->msg_id < (uint32_t)iter) {
		printf("ERROR: duplicate message ID %u at 0x%08x (want %d)\n",
		       rx_msg->msg_id, addr, iter);
		return -1;
	}
	if (rx_msg->msg_id > (uint32_t)iter) {
		printf("ERROR: out-of-order message ID %u at 0x%08x (want %d)\n",
		       rx_msg->msg_id, addr, iter);
		return -1;
	}
	if (rx_msg->data_len == 0u || rx_msg->data_len > MAX_PAYLOAD) {
		printf("ERROR: invalid payload length %u at 0x%08x\n",
		       rx_msg->data_len, addr);
		return -1;
	}
	if (rx_msg->data_len != PAYLOAD_LEN) {
		printf("ERROR: unexpected payload length %u at 0x%08x\n",
		       rx_msg->data_len, addr);
		return -1;
	}
	cksum = calc_checksum((const uint8_t *)rx_msg->data, rx_msg->data_len);
	if (cksum != rx_msg->checksum) {
		printf("ERROR: invalid response checksum 0x%x vs 0x%x at 0x%08x\n",
		       cksum, rx_msg->checksum, addr);
		return -1;
	}
	for (j = 0; j < PAYLOAD_LEN; j++) {
		uint8_t expect = (uint8_t)((iter + j) ^ xor_key);

		if (rx_msg->data[j] != expect) {
			printf("ERROR: data[%u]=0x%02x expected 0x%02x at 0x%08x\n",
			       j, rx_msg->data[j], expect, addr);
			return -1;
		}
	}
	return 0;
}

static int wait_response(uint32_t *rx_word)
{
	struct pollfd pfd = { .fd = fd_rx, .events = POLLIN };
	int waited_ms = 0;
	int pret = 0;
	ssize_t nbytes;

	while (!stop_flag && waited_ms < RX_TIMEOUT_MS) {
		int slice_ms = 100;

		if (slice_ms > (RX_TIMEOUT_MS - waited_ms)) {
			slice_ms = RX_TIMEOUT_MS - waited_ms;
		}

		pret = poll(&pfd, 1, slice_ms);
		if (pret > 0) {
			break;
		}
		if (pret < 0) {
			if (errno == EINTR) {
				continue;
			}
			printf("ERROR: poll RX failed: %s\n", strerror(errno));
			return -1;
		}
		waited_ms += slice_ms;
	}

	if (stop_flag) {
		return -1;
	}
	if (pret <= 0) {
		printf("ERROR: missing or delayed response (%d ms)\n", RX_TIMEOUT_MS);
		return -1;
	}

	nbytes = read(fd_rx, rx_word, sizeof(*rx_word));
	if (nbytes != (ssize_t)sizeof(*rx_word)) {
		printf("ERROR: Read failed: %s\n",
		       nbytes < 0 ? strerror(errno) : "short read");
		return -1;
	}
	return 0;
}

static int find_rpmsg_dev(const char *ept_name, char *dev_path, size_t path_len)
{
	DIR *dir;
	struct dirent *entry;
	char sysfs_name_path[256];
	char ept_name_buf[64];
	int sysfs_fd;
	ssize_t bytes_read;

	dir = opendir("/sys/class/rpmsg");
	if (!dir) {
		return -1;
	}

	while ((entry = readdir(dir)) != NULL) {
		int n;

		if (entry->d_name[0] == '.') {
			continue;
		}
		if (strlen(entry->d_name) > 32) {
			continue;
		}

		n = snprintf(sysfs_name_path, sizeof(sysfs_name_path),
			     "/sys/class/rpmsg/%s/name", entry->d_name);
		if (n < 0 || (size_t)n >= sizeof(sysfs_name_path)) {
			continue;
		}

		sysfs_fd = open(sysfs_name_path, O_RDONLY);
		if (sysfs_fd < 0) {
			continue;
		}

		bytes_read = read(sysfs_fd, ept_name_buf, sizeof(ept_name_buf) - 1);
		close(sysfs_fd);
		if (bytes_read <= 0) {
			continue;
		}
		if (ept_name_buf[bytes_read - 1] == '\n') {
			bytes_read--;
		}
		ept_name_buf[bytes_read] = '\0';

		if (strcmp(ept_name_buf, ept_name) == 0) {
			n = snprintf(dev_path, path_len, "/dev/%s", entry->d_name);
			if (n < 0 || (size_t)n >= path_len) {
				closedir(dir);
				return -1;
			}
			closedir(dir);
			return 0;
		}
	}

	closedir(dir);
	return -1;
}

static void sigint_handler(int sig_num)
{
	(void)sig_num;
	stop_flag = 1;
}

static void cleanup(void)
{
	if (fd_tx != -1) {
		ioctl(fd_tx, RPMSG_DESTROY_EPT_IOCTL);
		close(fd_tx);
		fd_tx = -1;
	}
	if (fd_rx != -1) {
		ioctl(fd_rx, RPMSG_DESTROY_EPT_IOCTL);
		close(fd_rx);
		fd_rx = -1;
	}
	if (fd_ctrl != -1) {
		close(fd_ctrl);
		fd_ctrl = -1;
	}
	if (sram_base != MAP_FAILED) {
		munmap(sram_base, (size_t)getpagesize());
		sram_base = MAP_FAILED;
	}
	if (mem_fd != -1) {
		close(mem_fd);
		mem_fd = -1;
	}
	printf("\nClosed files, exiting\n");
}

int main(void)
{
	pthread_t sender_thread, receiver_thread;
	int ioctl_ret;
	char rpmsg_dev_path[64];

	printf("==========================================\n");
	printf("A32 <-> M55-HP MHU1 Test (6.12 Kernel)\n");
	printf("==========================================\n");

	mem_fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (mem_fd < 0) {
		printf("ERROR: Cannot open /dev/mem: %s\n", strerror(errno));
		return -1;
	}
	sram_base = mmap(NULL, (size_t)getpagesize(), PROT_READ | PROT_WRITE,
			 MAP_SHARED, mem_fd, SRAM_PAGE_BASE);
	if (sram_base == MAP_FAILED) {
		printf("ERROR: mmap SRAM failed: %s\n", strerror(errno));
		cleanup();
		return -1;
	}

	fd_ctrl = open(RPMSG_CTRL0_DEV, O_RDWR);
	if (fd_ctrl == -1) {
		printf("ERROR: Cannot open %s: %s\n", RPMSG_CTRL0_DEV, strerror(errno));
		cleanup();
		return -1;
	}

	printf("Creating TX endpoint '%s'...\n", ept_tx_info.name);
	ioctl_ret = ioctl(fd_ctrl, RPMSG_CREATE_EPT_IOCTL, &ept_tx_info);
	if (ioctl_ret == -1) {
		printf("ERROR: TX IOCTL failed: %s\n", strerror(errno));
		cleanup();
		return -1;
	}

	printf("Creating RX endpoint '%s'...\n", ept_rx_info.name);
	ioctl_ret = ioctl(fd_ctrl, RPMSG_CREATE_EPT_IOCTL, &ept_rx_info);
	if (ioctl_ret == -1) {
		printf("ERROR: RX IOCTL failed: %s\n", strerror(errno));
		cleanup();
		return -1;
	}

	if (find_rpmsg_dev(ept_tx_info.name, rpmsg_dev_path, sizeof(rpmsg_dev_path)) == 0) {
		fd_tx = open(rpmsg_dev_path, O_RDWR);
		printf("Opened TX: %s\n", rpmsg_dev_path);
	} else {
		printf("ERROR: Cannot find rpmsg device for TX endpoint '%s'\n",
		       ept_tx_info.name);
		cleanup();
		return -1;
	}
	if (fd_tx == -1) {
		printf("ERROR: Cannot open TX rpmsg device: %s\n", strerror(errno));
		cleanup();
		return -1;
	}

	if (find_rpmsg_dev(ept_rx_info.name, rpmsg_dev_path, sizeof(rpmsg_dev_path)) == 0) {
		fd_rx = open(rpmsg_dev_path, O_RDWR);
		printf("Opened RX: %s\n\n", rpmsg_dev_path);
	} else {
		printf("ERROR: Cannot find rpmsg device for RX endpoint '%s'\n",
		       ept_rx_info.name);
		cleanup();
		return -1;
	}
	if (fd_rx == -1) {
		printf("ERROR: Cannot open RX rpmsg device: %s\n", strerror(errno));
		cleanup();
		return -1;
	}

	signal(SIGINT, sigint_handler);

	ioctl_ret = pthread_create(&sender_thread, NULL, send_thread, NULL);
	if (ioctl_ret != 0) {
		fprintf(stderr, "ERROR: Failed to create send_thread: %s\n",
			strerror(ioctl_ret));
		cleanup();
		return -1;
	}

	ioctl_ret = pthread_create(&receiver_thread, NULL, recv_thread, NULL);
	if (ioctl_ret != 0) {
		fprintf(stderr, "ERROR: Failed to create recv_thread: %s\n",
			strerror(ioctl_ret));
		stop_flag = 1;
		pthread_join(sender_thread, NULL);
		cleanup();
		return -1;
	}

	pthread_join(sender_thread, NULL);
	pthread_join(receiver_thread, NULL);

	print_summary();
	cleanup();
	return 0;
}

void *send_thread(void *arg)
{
	uint32_t tx_payload[2];
	int iterator;
	ssize_t nwritten;

	(void)arg;
	tx_payload[0] = REQ0_ADDR;
	tx_payload[1] = REQ1_ADDR;

	for (iterator = 0; iterator < ITERATIONS && !stop_flag; iterator++) {
		if (iterator > 0) {
			wait_iteration_done(iterator - 1);
			if (stop_flag) {
				break;
			}
		}

		printf("\n=== Iteration %d ===\n", iterator + 1);
		fill_request(REQ0_ADDR, iterator);
		fill_request(REQ1_ADDR, iterator);
		printf("A32: Sending 0x%08x, 0x%08x\n", tx_payload[0], tx_payload[1]);
		clock_gettime(CLOCK_MONOTONIC, &iter_start_time);

		nwritten = write(fd_tx, &tx_payload[0], sizeof(tx_payload[0]));
		if (nwritten != (ssize_t)sizeof(tx_payload[0])) {
			printf("ERROR: Write failed: %s\n",
			       nwritten < 0 ? strerror(errno) : "short write");
			stop_flag = 1;
			mark_iteration_done(iterator);
			break;
		}
		nwritten = write(fd_tx, &tx_payload[1], sizeof(tx_payload[1]));
		if (nwritten != (ssize_t)sizeof(tx_payload[1])) {
			printf("ERROR: Write failed: %s\n",
			       nwritten < 0 ? strerror(errno) : "short write");
			stop_flag = 1;
			mark_iteration_done(iterator);
			break;
		}
	}

	return NULL;
}

void *recv_thread(void *arg)
{
	uint32_t rx_word0;
	uint32_t rx_word1;
	int iterator;
	int ok;
	int got0;
	int got1;

	(void)arg;

	for (iterator = 0; iterator < ITERATIONS && !stop_flag; iterator++) {
		ok = 1;
		got0 = 0;
		got1 = 0;
		rx_word0 = 0;
		rx_word1 = 0;

		if (wait_response(&rx_word0) != 0) {
			ok = 0;
		} else {
			got0 = 1;
		}

		if (ok) {
			if (wait_response(&rx_word1) != 0) {
				ok = 0;
			} else {
				got1 = 1;
			}
		}

		if (ok) {
			struct timespec end_time;
			double rtt_ms;

			clock_gettime(CLOCK_MONOTONIC, &end_time);
			if (rx_word0 != RSP0_ADDR) {
				printf("ERROR: unexpected response address 0x%08x (want 0x%08x first)\n",
				       rx_word0, RSP0_ADDR);
				ok = 0;
			} else if (check_response(RSP0_ADDR, iterator) != 0) {
				ok = 0;
			} else if (rx_word1 != RSP1_ADDR) {
				printf("ERROR: unexpected response address 0x%08x (want 0x%08x second)\n",
				       rx_word1, RSP1_ADDR);
				ok = 0;
			} else if (check_response(RSP1_ADDR, iterator) != 0) {
				ok = 0;
			}

			if (!ok) {
				printf("A32: Received [0] = 0x%08x\n", rx_word0);
				printf("A32: Received [1] = 0x%08x\n", rx_word1);
				printf("Iteration %d: FAIL\n", iterator + 1);
				fail_count++;
				stop_flag = 1;
				mark_iteration_done(iterator);
				break;
			}

			printf("A32: Received [0] = 0x%08x\n", rx_word0);
			printf("A32: Received [1] = 0x%08x\n", rx_word1);
			rtt_ms = elapsed_ms(&iter_start_time, &end_time);
			printf("Iteration %d: PASS | Round-trip time: %.3f ms\n",
			       iterator + 1, rtt_ms);
			record_pass_rtt(rtt_ms);
			if (iterator + 1 < ITERATIONS) {
				sleep(1);
			}
			mark_iteration_done(iterator);
		} else {
			if (got0) {
				printf("A32: Received [0] = 0x%08x\n", rx_word0);
			}
			if (got1) {
				printf("A32: Received [1] = 0x%08x\n", rx_word1);
			}
			printf("Iteration %d: FAIL\n", iterator + 1);
			fail_count++;
			stop_flag = 1;
			mark_iteration_done(iterator);
			break;
		}
	}

	return NULL;
}