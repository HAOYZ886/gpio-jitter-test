/*
 * app_jitter.c
 * 用户空间程序：进程被调度执行时拉低GPIO
 */
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/types.h>
#include <sched.h>
#include <signal.h>

#define RTJ_IOCTL_SETUP		0
#define RTJ_IOCTL_PRE_INIT	1

struct rt_jitter_data {
	__u64	gpio_paddr_base;	/* gpio 寄存器的物理地址 */
	__u32	length;			/* 映射长度，通常为页大小的倍数 */
	__s32	gpio0_set_clr_off;	/* gpio0 的 set&clear 寄存器偏移 */
	__s32	gpio1_set_clr_off;	/* gpio1 的 set&clear 寄存器偏移，如果不指定gpio1，则不生效 */

	/* gpio 在 pinctrl 芯片的编号，可不指定 gpio1 ，则必须设为 -1 */
	__s32	gpio0_pin, gpio1_pin;
	/* gpio 在 gpio0_set_clr_off 寄存器的值 */
	/* 如果不指定 gpio1 ，则 gpio1_val 不生效 */
	__u32	gpio0_val, gpio1_val;

	__s8	gpio0_regulator[16];	/* optional */
	__s8	gpio1_regulator[16];	/* optional */

	__u32	use_wq;			/* 1: wq, 0: completion */
	__s64	interval_us;
};

/* 全志平台 */
struct rt_jitter_data jitter_data = {
	.gpio_paddr_base = 0x03604000,
	.length = 4096,
	.gpio0_set_clr_off = 0x110,
	.gpio1_set_clr_off = 0x210,

	.gpio0_pin = 39, .gpio0_val = 0x1 << 7,
	.gpio1_pin = 108, .gpio1_val = 0x1 << 12,

	.gpio0_regulator = {'\0'},
	.gpio1_regulator = {'\0'},

	.use_wq = 0,
	.interval_us = 32,
};

/* RK 平台 */
// struct rt_jitter_data jitter_data = {
// 	.gpio_paddr_base = 0xFD8A0000,
// 	.length = 4096,
// 	.gpio0_set_clr_off = 0x04,
// 	.gpio1_set_clr_off = -1,

// 	.gpio0_pin = 21, .gpio0_val = ((0x1 << 5) << 16) | (0x1 << 5),
// 	.gpio1_pin = -1, .gpio1_val = -1,

// 	.gpio0_regulator = {'\0'},
// 	.gpio1_regulator = {'\0'},

// 	.use_wq = 0,
// 	.interval_us = 32,
// };

void *map_base;

// 实时环境配置函数 (同前)
static void setup_realtime() 
{
	struct sched_param param;
	param.sched_priority = 80;
	sched_setscheduler(0, SCHED_FIFO, &param);
	mlockall(MCL_CURRENT | MCL_FUTURE);
}

int main(void) 
{
	int fd, mem_fd;
	char buf[1];
	struct gpiod_chip *chip;
	struct gpiod_line *line;

	// 1. 配置实时环境
	setup_realtime();
	printf("[APP] Real-time environment configured.\n");

	// 2. 打开内核模块创建的设备节点
	fd = open("/dev/jitter_dev", O_RDONLY);
	if (fd < 0) {
		perror("Open kernel dev failed");
		return -1;
	}

	if (ioctl(fd, RTJ_IOCTL_SETUP, jitter_data) < 0) {
		perror("IOCTL SETUP failed");
		return -1;
	}

	if (ioctl(fd, RTJ_IOCTL_PRE_INIT, NULL) < 0) {
		perror("IOCTL PRE_INIT failed");
		return -1;
	}

	// 3. 打开内存文件
	// 为了获取非缓存的映射，可以使用 O_SYNC 标志
	mem_fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (mem_fd < 0) {
		perror("Open /dev/mem failed");
		return -1;
	}

	// NULL: 让内核自动选择映射的虚拟地址
	// length: 映射区域大小
	// PROT_READ | PROT_WRITE: 读写权限
	// MAP_SHARED: 共享映射，写入会反映到设备
	// fd: /dev/mem 的文件描述符
	// phys_addr: 物理地址偏移
	void *gpio_data_reg_base = mmap(NULL, jitter_data.length, PROT_READ | PROT_WRITE,
				   MAP_SHARED, mem_fd, jitter_data.gpio_paddr_base);
	if (gpio_data_reg_base == MAP_FAILED) {
		perror("mmap failed");
		return -1;
	}
	volatile unsigned int *gpio0_reg = (unsigned int *)((char *)gpio_data_reg_base + jitter_data.gpio0_set_clr_off);
	volatile unsigned int *gpio1_reg = (unsigned int *)((char *)gpio_data_reg_base + jitter_data.gpio1_set_clr_off);

	printf("[APP] Waiting for interrupts. Check Oscilloscope.\n");

	// 4. 阻塞等待内核中断唤醒
	// 此时进程睡眠，不占用CPU
	if (jitter_data.gpio1_pin != -1) {
		while (1) {
			*gpio1_reg |= jitter_data.gpio1_val; // 拉高GPIO1
			if (read(fd, buf, 1) < 0) {
				continue;
			}

			*gpio0_reg ^= jitter_data.gpio0_val; // 拉低GPIO0
		}
	} else {
		while (1) {
			if (read(fd, buf, 1) < 0) {
				continue;
			}

			*gpio0_reg ^= jitter_data.gpio0_val; // 拉低GPIO0
		}
	}

	close(mem_fd);
	close(fd);
	return 0;
}
