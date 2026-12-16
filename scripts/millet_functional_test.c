// SPDX-License-Identifier: GPL-2.0
/*
 * Build with aarch64-linux-android35-clang -O2 millet_functional_test.c -o millet_test
 * Run as root on a test device with millet_monitor stopped. This test owns
 * the three Netlink subscriptions and creates a temporary binderfs device.
 */
#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/android/binder.h>
#include <linux/android/binderfs.h>
#include <linux/netlink.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define NETLINK_MILLET 31
#define MILLET_USER_PORT 0xabcddcbaULL
#define MILLET_KERNEL_PORT 0x12341234ULL
#define MILLET_TEST_UID_IN 10326
#define BINDER_TEST_UID 19989

enum millet_type {
	MILLET_SIG = 1,
	MILLET_BINDER = 2,
	MILLET_BINDER_ST = 3,
	MILLET_MEM = 4,
	MILLET_PKG = 5,
	MILLET_HS = 6,
};

enum millet_command {
	MILLET_REGISTER = 1,
	MILLET_EVENT = 2,
	MILLET_REQUEST = 3,
};

enum pkg_command {
	ADD_UID = 1,
	DEL_UID = 2,
	CLEAR_ALL_UID = 3,
};

struct millet_request {
	uint32_t type;
	uint32_t command;
	uint64_t source;
	uint64_t destination;
	uint8_t reserved[48];
	union {
		uint32_t binder_uid;
		struct {
			uint32_t operation;
			uint32_t uid;
		} pkg;
	};
};

struct wire_timespec64 {
	int64_t tv_sec;
	int64_t tv_nsec;
};

struct millet_message {
	uint32_t type;
	uint32_t channel;
	uint32_t command;
	uint32_t padding;
	uint64_t source;
	uint64_t destination;
	uint32_t uid;
	uint32_t reserved;
	struct wire_timespec64 timestamp;
	uint32_t binder_event;
	uint8_t private_data[44];
	union {
		struct {
			uint64_t reserved[2];
			uint32_t pid;
			uint32_t reason;
		} signal;
		struct {
			uint64_t reserved[2];
			uint32_t caller_uid;
			uint32_t caller_pid;
			uint32_t caller_tid;
			uint32_t target_pid;
			uint32_t oneway;
			uint32_t code;
		} transaction;
		struct {
			uint64_t reserved;
			uint32_t pid;
			uint32_t tid;
			uint32_t busy;
		} status;
		struct {
			uint32_t uid;
			uint32_t pid;
		} pkg;
	};
};

struct millet_socket {
	int fd;
	uint32_t type;
	uint32_t port;
};

static uint32_t sequence;
static int failures;

_Static_assert(sizeof(struct millet_request) == 80, "request ABI");
_Static_assert(sizeof(struct millet_message) == 144, "message ABI");

static void report(const char *name, bool ok, const char *detail)
{
	printf("%s %-28s %s\n", ok ? "PASS" : "FAIL", name,
	       detail ? detail : "");
	if (!ok)
		failures++;
}

static int write_all(int fd, const void *buffer, size_t size)
{
	const uint8_t *cursor = buffer;

	while (size) {
		ssize_t written = write(fd, cursor, size);

		if (written <= 0) {
			if (written < 0 && errno == EINTR)
				continue;
			return -1;
		}
		cursor += written;
		size -= written;
	}
	return 0;
}

static int open_millet_socket(struct millet_socket *socket_info, int type)
{
	struct sockaddr_nl address = {
		.nl_family = AF_NETLINK,
	};
	socklen_t address_length = sizeof(address);
	int fd;

	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_MILLET);
	if (fd < 0) {
		perror("socket(NETLINK_MILLET)");
		return -1;
	}

	if (bind(fd, (struct sockaddr *)&address, sizeof(address))) {
		perror("bind(NETLINK_MILLET)");
		close(fd);
		return -1;
	}
	if (getsockname(fd, (struct sockaddr *)&address, &address_length)) {
		perror("getsockname(NETLINK_MILLET)");
		close(fd);
		return -1;
	}

	socket_info->fd = fd;
	socket_info->type = type;
	socket_info->port = address.nl_pid;
	return 0;
}

static int send_request(int fd, const struct millet_request *request)
{
	struct sockaddr_nl kernel = {
		.nl_family = AF_NETLINK,
	};
	struct {
		struct nlmsghdr header;
		struct millet_request request;
	} packet;

	memset(&packet, 0, sizeof(packet));
	packet.header.nlmsg_len = sizeof(packet);
	packet.header.nlmsg_type = NLMSG_NOOP;
	packet.header.nlmsg_flags = NLM_F_REQUEST;
	packet.header.nlmsg_seq = ++sequence;
	packet.request = *request;

	if (sendto(fd, &packet, sizeof(packet), 0,
		   (struct sockaddr *)&kernel, sizeof(kernel)) < 0) {
		perror("sendto(NETLINK_MILLET)");
		return -1;
	}
	return 0;
}

static int64_t monotonic_ms(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec * 1000LL + now.tv_nsec / 1000000;
}

/* One Millet message per datagram. Ignore unrelated events until the deadline. */
static int receive(const struct millet_socket *sock, uint32_t type,
		   uint32_t command, int timeout_ms, struct millet_message *msg)
{
	int64_t deadline = monotonic_ms() + timeout_ms;
	struct pollfd pfd = { .fd = sock->fd, .events = POLLIN };
	struct {
		struct nlmsghdr header;
		struct millet_message body;
	} packet;

	for (;;) {
		struct sockaddr_nl peer = {};
		socklen_t size = sizeof(peer);
		int64_t left = deadline - monotonic_ms();
		ssize_t n;

		if (left <= 0)
			return 0;
		int ready = poll(&pfd, 1, left);
		if (ready < 0 && errno == EINTR)
			continue;
		if (ready <= 0)
			return ready;
		n = recvfrom(sock->fd, &packet, sizeof(packet), MSG_TRUNC | MSG_DONTWAIT,
			     (struct sockaddr *)&peer, &size);
		if (n < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (n != sizeof(packet) || peer.nl_pid || packet.header.nlmsg_len != n ||
		    packet.header.nlmsg_type == NLMSG_ERROR)
			return -1;
		if (packet.body.type != type)
			continue;
		if (packet.body.command != command || packet.body.channel != sock->type ||
		    packet.body.source != MILLET_KERNEL_PORT ||
		    packet.body.destination != MILLET_USER_PORT)
			return -1;
		*msg = packet.body;
		return 1;
	}
}

static int register_type(struct millet_socket *sock)
{
	struct millet_request request = {
		.type = sock->type, .command = MILLET_REGISTER,
		.source = MILLET_USER_PORT, .destination = MILLET_KERNEL_PORT,
	};
	struct millet_message reply;
	char detail[80];

	snprintf(detail, sizeof(detail), "type=%u port=%u", sock->type, sock->port);
	if (send_request(sock->fd, &request) ||
	    receive(sock, sock->type, MILLET_REGISTER, 1000, &reply) != 1) {
		report("netlink_register", false, detail);
		return -1;
	}
	report("netlink_register", true, detail);
	return 0;
}

static int write_text_file(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	int ret;

	if (fd < 0)
		return -1;
	ret = write_all(fd, text, strlen(text));
	if (close(fd) && !ret)
		ret = -1;
	return ret;
}

static bool read_file(const char *path, char *buffer, size_t size)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t count;

	if (fd < 0)
		return false;
	count = read(fd, buffer, size - 1);
	close(fd);
	if (count < 0)
		return false;
	buffer[count] = '\0';
	return true;
}

static int wait_cgroup_frozen(const char *events_path, bool frozen)
{
	int waited = 0;

	while (waited < 2000) {
		char events[256];

		if (read_file(events_path, events, sizeof(events)) &&
		    strstr(events, frozen ? "frozen 1" : "frozen 0"))
			return 0;
		usleep(10000);
		waited += 10;
	}
	return -1;
}

static int set_test_uid(uid_t uid)
{
	if (setgid(uid))
		return -1;
	if (setuid(uid))
		return -1;
	return 0;
}

static int send_pkg_request(struct millet_socket *socket_info,
			    uint32_t operation, uint32_t uid)
{
	struct millet_request request = {
		.type = MILLET_PKG,
		.command = MILLET_REQUEST,
		.source = MILLET_USER_PORT,
		.destination = MILLET_KERNEL_PORT,
		.pkg = {
			.operation = operation,
			.uid = uid,
		},
	};

	return send_request(socket_info->fd, &request);
}

static void stop_child(pid_t pid)
{
	if (pid <= 0)
		return;
	kill(pid, SIGKILL);
	while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
		continue;
}

static bool wait_byte(int fd)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	char byte;

	return poll(&pfd, 1, 2000) > 0 && read(fd, &byte, 1) == 1;
}

static void test_packet_hook(struct millet_socket *sock)
{
	struct sockaddr_in addr = {
		.sin_family = AF_INET,
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK),
	};
	socklen_t size = sizeof(addr);
	struct millet_message msg;
	int notify[2], client = -1;
	pid_t child;
	bool ok = false;

	if (pipe2(notify, O_CLOEXEC)) {
		report("pkg_setup", false, strerror(errno));
		return;
	}
	child = fork();
	if (!child) {
		close(notify[0]);
		if (set_test_uid(MILLET_TEST_UID_IN))
			_exit(1);
		int server = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (server < 0 || bind(server, (struct sockaddr *)&addr, size) ||
		    listen(server, 1) || getsockname(server, (struct sockaddr *)&addr, &size) ||
		    write_all(notify[1], &addr, sizeof(addr)))
			_exit(1);
		int peer = accept(server, NULL, NULL);
		char byte;
		while (peer >= 0 && read(peer, &byte, 1) == 1)
			if (write(notify[1], &byte, 1) != 1)
				break;
		_exit(0);
	}
	close(notify[1]);
	struct pollfd pfd = { .fd = notify[0], .events = POLLIN };
	if (child < 0 || poll(&pfd, 1, 2000) <= 0 ||
	    read(notify[0], &addr, sizeof(addr)) != sizeof(addr))
		goto out;
	client = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, IPPROTO_TCP);
	if (client < 0)
		goto out;
	if (connect(client, (struct sockaddr *)&addr, size)) {
		struct pollfd connect_fd = { .fd = client, .events = POLLOUT };
		int error;
		socklen_t len = sizeof(error);

		if (errno != EINPROGRESS || poll(&connect_fd, 1, 2000) <= 0 ||
		    getsockopt(client, SOL_SOCKET, SO_ERROR, &error, &len) || error)
			goto out;
	}
	/* Arm only after the TCP handshake. Confirm the server read each byte. */
	if (send_pkg_request(sock, ADD_UID, MILLET_TEST_UID_IN) ||
	    write(client, "A", 1) != 1 || !wait_byte(notify[0]) ||
	    receive(sock, MILLET_PKG, MILLET_EVENT, 2000, &msg) != 1 ||
	    msg.uid != MILLET_TEST_UID_IN || msg.pkg.uid != MILLET_TEST_UID_IN)
		goto out;
	ok = write(client, "B", 1) == 1 && wait_byte(notify[0]) &&
	     receive(sock, MILLET_PKG, MILLET_EVENT, 250, &msg) == 0;
out:
	if (send_pkg_request(sock, DEL_UID, MILLET_TEST_UID_IN))
		ok = false;
	if (client >= 0)
		close(client);
	close(notify[0]);
	stop_child(child);
	report("pkg_inbound_once", ok, "check both UID fields and second packet");
}

static bool expect_signal(struct millet_socket *sock, pid_t pid)
{
	struct millet_message msg;

	return receive(sock, MILLET_SIG, MILLET_EVENT, 1500, &msg) == 1 &&
	       msg.signal.pid == (uint32_t)pid && msg.uid == getuid();
}

static void test_signal_dedup(struct millet_socket *sock)
{
	char dir[128], procs[160], freeze[160], events[160], text[32];
	pid_t children[2] = {};
	struct millet_message msg;
	sigset_t blocked, old;
	bool ok = false;

	snprintf(dir, sizeof(dir), "/sys/fs/cgroup/system/uid_0/millet_test_%d", getpid());
	if (mkdir(dir, 0755)) {
		report("signal_setup", false, strerror(errno));
		return;
	}
	snprintf(procs, sizeof(procs), "%s/cgroup.procs", dir);
	snprintf(freeze, sizeof(freeze), "%s/cgroup.freeze", dir);
	snprintf(events, sizeof(events), "%s/cgroup.events", dir);
	/* Keep both targets alive when the first freeze ends. */
	sigemptyset(&blocked);
	sigaddset(&blocked, SIGTERM);
	if (sigprocmask(SIG_BLOCK, &blocked, &old)) {
		report("signal_setup", false, strerror(errno));
		rmdir(dir);
		return;
	}
	for (int i = 0; i < 2; i++) {
		children[i] = fork();
		if (children[i] < 0)
			goto out;
		if (!children[i]) {
			for (;;)
				pause();
		}
		snprintf(text, sizeof(text), "%d", children[i]);
		if (write_text_file(procs, text))
			goto out;
	}
	if (write_text_file(freeze, "1") || wait_cgroup_frozen(events, true))
		goto out;
	pid_t a = children[0], b = children[1];
	if (kill(a, SIGTERM) || kill(a, SIGTERM) || kill(b, SIGTERM) || kill(a, SIGTERM) ||
	    !expect_signal(sock, a) || !expect_signal(sock, b) ||
	    receive(sock, MILLET_SIG, MILLET_EVENT, 350, &msg) != 0)
		goto out;
	ok = !write_text_file(freeze, "0") && !wait_cgroup_frozen(events, false) &&
	     !write_text_file(freeze, "1") && !wait_cgroup_frozen(events, true) &&
	     !kill(a, SIGTERM) && expect_signal(sock, a);
out:
	if (write_text_file(freeze, "0"))
		ok = false;
	for (int i = 0; i < 2; i++)
		stop_child(children[i]);
	sigprocmask(SIG_SETMASK, &old, NULL);
	if (rmdir(dir))
		ok = false;
	report("signal_dedup", ok, "A,A,B,A yields A,B then A after refreeze");
}

static void test_hs(struct millet_socket *sock)
{
	struct millet_request request = {
		.type = MILLET_HS, .command = MILLET_REQUEST,
		.source = MILLET_USER_PORT, .destination = MILLET_KERNEL_PORT,
	};
	struct millet_message msg;

	report("handshake", !send_request(sock->fd, &request) &&
	       receive(sock, MILLET_HS, MILLET_EVENT, 1000, &msg) == 1,
	       "HS event on signal channel");
}

static bool expect_status(struct millet_socket *sock, pid_t pid, pid_t tid, bool busy)
{
	struct millet_request request = {
		.type = MILLET_BINDER_ST, .command = MILLET_REQUEST,
		.source = MILLET_USER_PORT, .destination = MILLET_KERNEL_PORT,
		.binder_uid = BINDER_TEST_UID,
	};
	struct millet_message msg = {};

	if (send_request(sock->fd, &request) ||
	    receive(sock, MILLET_BINDER_ST, MILLET_EVENT, 1500, &msg) != 1)
		return false;
	printf("binder pid/tid/busy %u/%u/%u expected %d/%d/%d\n",
	       msg.status.pid, msg.status.tid, msg.status.busy, pid, tid, busy);
	return msg.uid == BINDER_TEST_UID && msg.status.pid == (uint32_t)pid &&
	       msg.status.tid == (uint32_t)tid && msg.status.busy == busy;
}

/* Hold a synchronous call first on proc->todo, then on the receiver's stack. */
static void binder_server(const char *path, int sync)
{
	int fd = open(path, O_RDWR | O_CLOEXEC);
	uint32_t enter = BC_ENTER_LOOPER;
	uint32_t commands[128];
	struct binder_write_read io = {
		.write_size = sizeof(enter), .write_buffer = (uintptr_t)&enter,
		.read_size = sizeof(commands), .read_buffer = (uintptr_t)commands,
	};

	if (fd < 0 || mmap(NULL, 1 << 20, PROT_READ, MAP_PRIVATE, fd, 0) == MAP_FAILED ||
	    ioctl(fd, BINDER_SET_CONTEXT_MGR, 0) || set_test_uid(BINDER_TEST_UID)) {
		perror("binder server");
		_exit(1);
	}
	if (write(sync, "I", 1) != 1 || !wait_byte(sync) ||
	    ioctl(fd, BINDER_WRITE_READ, &io) ||
	    io.read_consumed < 2 * sizeof(uint32_t) ||
	    commands[1] != BR_TRANSACTION || write(sync, "B", 1) != 1)
		_exit(1);
	while (pause() < 0 && errno == EINTR)
		continue;
	_exit(0);
}

static void test_binder_status(struct millet_socket *sock)
{
	struct binderfs_device device = {};
	char path[320];
	int sync[2] = { -1, -1 };
	int client = -1;
	pid_t child = -1;
	bool ok = false;
	struct {
		uint32_t command;
		struct binder_transaction_data txn;
	} __attribute__((packed)) call = { .command = BC_TRANSACTION };
	struct binder_write_read io = {
		.write_size = sizeof(call), .write_buffer = (uintptr_t)&call,
	};

	int ctl = open("/dev/binderfs/binder-control", O_RDWR | O_CLOEXEC);
	snprintf(device.name, sizeof(device.name), "millet-test-%d", getpid());
	if (ctl < 0 || ioctl(ctl, BINDER_CTL_ADD, &device)) {
		report("binder_setup", false, strerror(errno));
		if (ctl >= 0)
			close(ctl);
		return;
	}
	close(ctl);
	snprintf(path, sizeof(path), "/dev/binderfs/%s", device.name);
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sync))
		goto out;
	child = fork();
	if (!child) {
		close(sync[0]);
		binder_server(path, sync[1]);
	}
	close(sync[1]);
	if (child < 0 || !wait_byte(sync[0]) || !expect_status(sock, child, 0, false))
		goto out;
	client = open(path, O_RDWR | O_CLOEXEC);
	if (client < 0 || ioctl(client, BINDER_WRITE_READ, &io) ||
	    io.write_consumed != sizeof(call) || !expect_status(sock, child, 0, true))
		goto out;
	ok = write(sync[0], "R", 1) == 1 && wait_byte(sync[0]) &&
	     expect_status(sock, child, child, true);
out:
	if (sync[0] >= 0)
		close(sync[0]);
	if (client >= 0)
		close(client);
	stop_child(child);
	if (unlink(path))
		ok = false;
	report("binder_status", ok, "idle, queued, awaiting reply");
}

static void close_socket(struct millet_socket *socket_info)
{
	if (socket_info->fd >= 0) {
		close(socket_info->fd);
		socket_info->fd = -1;
	}
}

int main(void)
{
	struct millet_socket signal_socket = { .fd = -1 };
	struct millet_socket binder_socket = { .fd = -1 };
	struct millet_socket pkg_socket = { .fd = -1 };

	signal(SIGPIPE, SIG_IGN);
	setvbuf(stdout, NULL, _IONBF, 0);
	setvbuf(stderr, NULL, _IONBF, 0);
	printf("millet functional test pid=%d uid=%d\n", getpid(), getuid());

	if (getuid()) {
		fprintf(stderr, "test must run as uid 0\n");
		return 2;
	}
	if (open_millet_socket(&signal_socket, MILLET_SIG) ||
	    open_millet_socket(&binder_socket, MILLET_BINDER) ||
	    open_millet_socket(&pkg_socket, MILLET_PKG)) {
		fprintf(stderr, "failed to open Millet test sockets\n");
		return 2;
	}

	if (register_type(&signal_socket) ||
	    register_type(&binder_socket) ||
	    register_type(&pkg_socket))
		goto out;

	test_packet_hook(&pkg_socket);
	test_signal_dedup(&signal_socket);
	test_binder_status(&binder_socket);
	test_hs(&signal_socket);

out:
	close_socket(&signal_socket);
	close_socket(&binder_socket);
	close_socket(&pkg_socket);
	printf("RESULT failures=%d\n", failures);
	return failures ? 1 : 0;
}
