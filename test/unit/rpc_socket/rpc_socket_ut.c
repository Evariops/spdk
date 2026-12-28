/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* The RPC server over real sockets: only its owner reaches it, a listen that fails leaves nothing,
 * and the audit names who asked. */

#include "spdk/stdinc.h"
#include <netinet/in.h>
#include <sys/file.h>

#include "spdk/log.h"
#include "spdk_internal/cunit.h"

static bool g_chmod_fails;

static int
ut_chmod(const char *path, mode_t mode)
{
	if (g_chmod_fails) {
		errno = EPERM;
		return -1;
	}
	return chmod(path, mode);
}

#define chmod(path, mode) ut_chmod(path, mode)
#include "rpc/rpc.c"
#undef chmod
#include "jsonrpc/jsonrpc_server.c"
#include "jsonrpc/jsonrpc_server_tcp.c"

static char g_dir[] = "/tmp/rpc_socket_ut.XXXXXX";
static char g_path[sizeof(g_dir) + 16];

/* The last line of the audit */
static char g_audit[256];

static void
logged(int level, const char *file, const int line, const char *func, const char *format,
       va_list args)
{
	if (strncmp(format, "audit ", 6) == 0) {
		vsnprintf(g_audit, sizeof(g_audit), format, args);
	}
}

/* The method kept for later */
static struct spdk_jsonrpc_request *g_kept;

static void
rpc_ut_audited(struct spdk_jsonrpc_request *request, const struct spdk_json_val *params)
{
	spdk_jsonrpc_request_audit(request, "ut_audited", "name=lvs/vol");
	spdk_jsonrpc_send_bool_response(request, true);
}
SPDK_RPC_REGISTER("ut_audited", rpc_ut_audited, SPDK_RPC_STARTUP | SPDK_RPC_RUNTIME)

static void
rpc_ut_kept(struct spdk_jsonrpc_request *request, const struct spdk_json_val *params)
{
	g_kept = request;
}
SPDK_RPC_REGISTER("ut_kept", rpc_ut_kept, SPDK_RPC_STARTUP | SPDK_RPC_RUNTIME)

static int
client(const struct sockaddr *addr, socklen_t len)
{
	int fd = socket(addr->sa_family, SOCK_STREAM, 0);

	SPDK_CU_ASSERT_FATAL(fd >= 0);
	SPDK_CU_ASSERT_FATAL(connect(fd, addr, len) == 0);
	return fd;
}

static void
turn(struct spdk_jsonrpc_server *server)
{
	int i;

	for (i = 0; i < 5; i++) {
		spdk_jsonrpc_server_poll(server);
	}
}

static void
client_calls(struct spdk_jsonrpc_server *server, int fd, const char *method)
{
	char buf[256];
	int n;

	n = snprintf(buf, sizeof(buf), "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"%s\"}", method);
	CU_ASSERT(send(fd, buf, n, 0) == n);
	turn(server);
}

static bool
client_is_answered(int fd)
{
	char buf[256];
	ssize_t n = recv(fd, buf, sizeof(buf) - 1, MSG_DONTWAIT);

	buf[spdk_max(n, 0)] = '\0';
	return strstr(buf, "\"result\":true") != NULL;
}

static int
count_dir(const char *path)
{
	DIR *dir = opendir(path);
	int n = 0;

	SPDK_CU_ASSERT_FATAL(dir != NULL);
	while (readdir(dir) != NULL) {
		n++;
	}
	closedir(dir);
	return n;
}

static mode_t
mode_of(const char *path)
{
	struct stat st;

	return stat(path, &st) == 0 ? st.st_mode & 07777 : 0;
}

/* Whatever the process creates its files with, before and after. */
static void
test_owner_only(void)
{
	mode_t before = umask(0), after;
	struct spdk_rpc_server *server;

	server = spdk_rpc_server_listen(g_path);
	after = umask(before);
	SPDK_CU_ASSERT_FATAL(server != NULL);
	CU_ASSERT(after == 0);
	CU_ASSERT(mode_of(g_path) == 0600);
	spdk_rpc_server_close(server);
	CU_ASSERT(count_dir(g_dir) == 2);
}

/* A socket whose mode is not known to be right is not served: neither the socket, its file nor
 * the lock is left, and the next listen has the path. */
static void
test_listen_fails(void)
{
	int fds = count_dir("/proc/self/fd");
	struct spdk_rpc_server *server;

	g_chmod_fails = true;
	CU_ASSERT(spdk_rpc_server_listen(g_path) == NULL);
	g_chmod_fails = false;
	CU_ASSERT(count_dir("/proc/self/fd") == fds);
	/* "." and ".." */
	CU_ASSERT(count_dir(g_dir) == 2);

	server = spdk_rpc_server_listen(g_path);
	SPDK_CU_ASSERT_FATAL(server != NULL);
	spdk_rpc_server_close(server);
	CU_ASSERT(count_dir("/proc/self/fd") == fds);
}

/* The process at the other end is named, when there is one to name. */
static void
test_audit(void)
{
	struct sockaddr_un un = { .sun_family = AF_UNIX };
	struct sockaddr_in in = {
		.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)
	};
	struct spdk_jsonrpc_server *tcp;
	struct spdk_rpc_server *server;
	socklen_t len = sizeof(in);
	char expected[256];
	pid_t pid;
	uid_t uid;
	gid_t gid;
	int fd;

	server = spdk_rpc_server_listen(g_path);
	SPDK_CU_ASSERT_FATAL(server != NULL);
	snprintf(un.sun_path, sizeof(un.sun_path), "%s", g_path);
	fd = client((struct sockaddr *)&un, sizeof(un));
	client_calls(server->jsonrpc_server, fd, "ut_audited");
	CU_ASSERT(client_is_answered(fd));
	snprintf(expected, sizeof(expected),
		 "audit rpc=ut_audited peer=pid:%d,uid:%u,gid:%u name=lvs/vol\n",
		 (int)getpid(), geteuid(), getegid());
	CU_ASSERT_STRING_EQUAL(g_audit, expected);

	client_calls(server->jsonrpc_server, fd, "ut_kept");
	SPDK_CU_ASSERT_FATAL(g_kept != NULL);
	CU_ASSERT(spdk_jsonrpc_request_get_peer_ucred(g_kept, &pid, &uid, &gid) == 0);
	CU_ASSERT(pid == getpid() && uid == geteuid() && gid == getegid());
	CU_ASSERT(spdk_jsonrpc_request_get_peer_ucred(g_kept, NULL, NULL, NULL) == 0);
	/* it leaves before its answer: it asked all the same */
	close(fd);
	turn(server->jsonrpc_server);
	CU_ASSERT(spdk_jsonrpc_request_get_peer_ucred(g_kept, &pid, &uid, &gid) == 0);
	CU_ASSERT(pid == getpid() && uid == geteuid() && gid == getegid());
	/* the server went before the answer, and its connections with it */
	spdk_rpc_server_close(server);
	CU_ASSERT(spdk_jsonrpc_request_get_peer_ucred(g_kept, &pid, &uid, &gid) == -ENOTSUP);
	spdk_jsonrpc_request_audit(g_kept, "ut_kept", NULL);
	CU_ASSERT_STRING_EQUAL(g_audit, "audit rpc=ut_kept peer=unknown\n");
	spdk_jsonrpc_send_bool_response(g_kept, true);

	/* Over TCP the kernel answers too, with nobody's identity. */
	tcp = spdk_jsonrpc_server_listen(AF_INET, 0, (struct sockaddr *)&in, sizeof(in),
					 jsonrpc_handler);
	SPDK_CU_ASSERT_FATAL(tcp != NULL);
	SPDK_CU_ASSERT_FATAL(getsockname(tcp->sockfd, (struct sockaddr *)&in, &len) == 0);
	fd = client((struct sockaddr *)&in, sizeof(in));
	client_calls(tcp, fd, "ut_audited");
	CU_ASSERT(client_is_answered(fd));
	CU_ASSERT_STRING_EQUAL(g_audit, "audit rpc=ut_audited peer=unknown name=lvs/vol\n");
	close(fd);
	turn(tcp);
	spdk_jsonrpc_server_shutdown(tcp);
}

int
main(int argc, char **argv)
{
	CU_pSuite suite = NULL;
	unsigned int failures;

	if (mkdtemp(g_dir) == NULL) {
		perror(g_dir);
		return 2;
	}
	snprintf(g_path, sizeof(g_path), "%s/rpc.sock", g_dir);
	spdk_log_open(logged);

	CU_initialize_registry();
	suite = CU_add_suite("rpc_socket", NULL, NULL);
	CU_ADD_TEST(suite, test_owner_only);
	CU_ADD_TEST(suite, test_listen_fails);
	CU_ADD_TEST(suite, test_audit);

	failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	rmdir(g_dir);
	return failures;
}
