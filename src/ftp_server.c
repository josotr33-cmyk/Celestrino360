#include "ftp_server.h"
#include "metadata.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef WAVE360_HOST_TEST
#include "xsdk/kernel.h"
#include "xsdk/net.h"
#include "xsdk/thread.h"

// Boost XAM network buffers (63 KB send/recv, 64 stream sockets) for fast LAN transfers
const XsdkNetworkLimits xsdk_network_limits = {
	.stream_sockets = 64,
	.datagram_sockets = 16,
	.receive_kb = 63,
	.send_kb = 63,
};
#endif

enum {
	FTP_MAX_CLIENTS = 3,
	FTP_CMD_BUF = 1024,
	FTP_IO_BUF = 65536,
	FTP_LIST_CAP = 131072,
	FTP_PASV_PORT_MIN = 50100,
	FTP_PASV_PORT_MAX = 50199,
};

typedef enum {
	DATA_NONE = 0,
	DATA_LIST,
	DATA_RETR,
	DATA_STOR,
} DataMode;

typedef struct {
	bool active;
	int ctrl_fd;
	char cmd_buf[FTP_CMD_BUF];
	size_t cmd_len;

	char cwd[FTP_MAX_PATH];         // Virtual POSIX path, always starts with '/'
	char rename_from[FTP_MAX_PATH]; // Native path staged by RNFR
	bool logged_in;
	uint64_t rest_offset;

	// Passive / Active data channel
	int pasv_listen_fd;
	int data_fd;
	bool has_port_peer;
	struct sockaddr_in port_peer;

	DataMode data_mode;
	int file_fd;
	char active_native_path[FTP_MAX_PATH];
	char active_file_name[96];
	uint64_t xfer_bytes;

	char *list_buf;
	size_t list_len;
	size_t list_sent;

	uint8_t *io_buf;
	size_t io_len;
	size_t io_off;
} FtpClient;

struct FtpServer {
	volatile int running;
	int listen_fd;
	uint16_t bound_port;
	uint16_t preferred_port;
	uint16_t next_pasv_port;

	pthread_mutex_t lock;
	FtpDriveMap drives[FTP_MAX_DRIVES];
	int drive_count;

	// Snapshot fields protected by lock
	bool link_up;
	bool has_ip;
	uint32_t ip_be;
	char ip_str[32];
	int active_clients;
	bool transferring;
	uint32_t files_uploaded;
	uint32_t upload_seq;
	uint32_t image_upload_seq;
	uint64_t total_bytes_rx;
	char last_uploaded_name[96];
	char last_uploaded_path[256];
	char status_text[96];

	FtpClient clients[FTP_MAX_CLIENTS];

#ifndef WAVE360_HOST_TEST
	HANDLE thread_handle;
#else
	pthread_t thread_handle;
	bool thread_started;
#endif
};

static void set_nonblock(int fd)
{
	if (fd < 0)
		return;
	int fl = fcntl(fd, F_GETFL, 0);
	if (fl >= 0)
		(void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static void send_all_reply(int fd, const char *msg)
{
	if (fd < 0 || !msg)
		return;
	size_t len = strlen(msg);
	size_t off = 0;
	int tries = 0;
	while (off < len && tries < 60) {
		ssize_t n = send(fd, msg + off, len - off, 0);
		if (n > 0) {
			off += (size_t)n;
		} else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
			tries++;
#ifndef WAVE360_HOST_TEST
			xsdk_thread_sleep(5);
#else
			usleep(5000);
#endif
		} else {
			break;
		}
	}
}

static void replyf(FtpClient *c, const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	send_all_reply(c->ctrl_fd, buf);
}

static void close_data_channel(FtpClient *c)
{
	if (c->data_fd >= 0) {
		close(c->data_fd);
		c->data_fd = -1;
	}
	if (c->pasv_listen_fd >= 0) {
		close(c->pasv_listen_fd);
		c->pasv_listen_fd = -1;
	}
	if (c->file_fd >= 0) {
		close(c->file_fd);
		c->file_fd = -1;
	}
	c->data_mode = DATA_NONE;
	c->list_len = 0;
	c->list_sent = 0;
	c->io_len = 0;
	c->io_off = 0;
	c->has_port_peer = false;
	c->active_native_path[0] = '\0';
	c->active_file_name[0] = '\0';
	c->xfer_bytes = 0;
}

static void client_reset(FtpClient *c)
{
	close_data_channel(c);
	if (c->ctrl_fd >= 0) {
		close(c->ctrl_fd);
		c->ctrl_fd = -1;
	}
	c->active = false;
	c->cmd_len = 0;
	c->cwd[0] = '/';
	c->cwd[1] = '\0';
	c->rename_from[0] = '\0';
	c->logged_in = false;
	c->rest_offset = 0;
}

static void format_ipv4(uint32_t ip_be, char *out, size_t cap)
{
	const uint8_t *b = (const uint8_t *)&ip_be;
	snprintf(out, cap, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
}

static void refresh_network_info(FtpServer *srv)
{
#ifndef WAVE360_HOST_TEST
	uint32_t link = 0;
	bool link_up = (xsdk_net_link(&link) == 0 && (link & XSDK_NET_LINK_ACTIVE) != 0);
	struct in_addr addr;
	memset(&addr, 0, sizeof(addr));
	bool has_ip = (xsdk_net_address(&addr) == 0 && addr.s_addr != 0);

	pthread_mutex_lock(&srv->lock);
	srv->link_up = link_up;
	srv->has_ip = has_ip;
	if (has_ip) {
		srv->ip_be = addr.s_addr;
		format_ipv4(addr.s_addr, srv->ip_str, sizeof(srv->ip_str));
	} else {
		srv->ip_be = 0;
		srv->ip_str[0] = '\0';
	}
	pthread_mutex_unlock(&srv->lock);
#else
	pthread_mutex_lock(&srv->lock);
	srv->link_up = true;
	srv->has_ip = true;
	srv->ip_be = htonl(INADDR_LOOPBACK);
	snprintf(srv->ip_str, sizeof(srv->ip_str), "127.0.0.1");
	pthread_mutex_unlock(&srv->lock);
#endif
}

static void update_status_summary(FtpServer *srv)
{
	int clients = 0;
	bool xfer = false;
	for (int i = 0; i < FTP_MAX_CLIENTS; i++) {
		if (srv->clients[i].active) {
			clients++;
			if (srv->clients[i].data_mode == DATA_STOR || srv->clients[i].data_mode == DATA_RETR)
				xfer = true;
		}
	}

	pthread_mutex_lock(&srv->lock);
	srv->active_clients = clients;
	srv->transferring = xfer;
	if (!srv->running || srv->listen_fd < 0) {
		snprintf(srv->status_text, sizeof(srv->status_text), "Desligado");
	} else if (!srv->link_up) {
		snprintf(srv->status_text, sizeof(srv->status_text), "Sem cabo de rede ou Wi-Fi");
	} else if (!srv->has_ip) {
		snprintf(srv->status_text, sizeof(srv->status_text), "Aguardando IP do roteador...");
	} else if (xfer) {
		snprintf(srv->status_text, sizeof(srv->status_text), "Transferindo arquivos...");
	} else if (clients > 0) {
		snprintf(srv->status_text, sizeof(srv->status_text), "Conectado (%d %s)",
			clients, clients == 1 ? "celular" : "conexões");
	} else {
		snprintf(srv->status_text, sizeof(srv->status_text), "Ativo · Aguardando celular");
	}
	pthread_mutex_unlock(&srv->lock);
}

// Normalize virtual FTP path relative to client's cwd (resolves '.', '..', '//', '\')
static void normalize_virtual_path(const char *cwd, const char *arg, char *out, size_t cap)
{
	char combined[FTP_MAX_PATH * 2];
	if (!arg || !arg[0]) {
		snprintf(combined, sizeof(combined), "%s", cwd ? cwd : "/");
	} else if (arg[0] == '/' || arg[0] == '\\') {
		snprintf(combined, sizeof(combined), "%s", arg);
	} else {
		size_t cl = strlen(cwd);
		if (cl > 0 && cwd[cl - 1] == '/')
			snprintf(combined, sizeof(combined), "%s%s", cwd, arg);
		else
			snprintf(combined, sizeof(combined), "%s/%s", cwd, arg);
	}

	const char *segs[64];
	int nseg = 0;
	char *p = combined;
	while (*p) {
		while (*p == '/' || *p == '\\')
			p++;
		if (!*p)
			break;
		char *start = p;
		while (*p && *p != '/' && *p != '\\')
			p++;
		if (*p)
			*p++ = '\0';
		if (strcmp(start, ".") == 0) {
			continue;
		} else if (strcmp(start, "..") == 0) {
			if (nseg > 0)
				nseg--;
		} else if (nseg < 64) {
			segs[nseg++] = start;
		}
	}

	if (nseg == 0) {
		snprintf(out, cap, "/");
		return;
	}

	size_t o = 0;
	for (int i = 0; i < nseg; i++) {
		int w = snprintf(out + o, cap - o, "/%s", segs[i]);
		if (w <= 0 || o + (size_t)w >= cap)
			break;
		o += (size_t)w;
	}
}

// Map normalized virtual path -> native xsdk path.
// Returns: 0 = invalid, 1 = virtual root "/", 2 = mapped native path written to native_out
static int resolve_native_path(FtpServer *srv, const char *vpath, char *native_out, size_t cap)
{
	if (!vpath || strcmp(vpath, "/") == 0)
		return 1;

	const char *p = vpath;
	while (*p == '/')
		p++;
	if (!*p)
		return 1;

	const char *slash = strchr(p, '/');
	size_t dlen = slash ? (size_t)(slash - p) : strlen(p);
	const char *rest = slash ? (slash + 1) : "";

	FtpDriveMap drives_copy[FTP_MAX_DRIVES];
	int dcount = 0;
	pthread_mutex_lock(&srv->lock);
	dcount = srv->drive_count;
	if (dcount > FTP_MAX_DRIVES) dcount = FTP_MAX_DRIVES;
	memcpy(drives_copy, srv->drives, (size_t)dcount * sizeof(FtpDriveMap));
	pthread_mutex_unlock(&srv->lock);

	for (int i = 0; i < dcount; i++) {
		if (strlen(drives_copy[i].label) == dlen && strncasecmp(drives_copy[i].label, p, dlen) == 0) {
			size_t nlen = strlen(drives_copy[i].native);
			bool has_sep = (nlen > 0 && drives_copy[i].native[nlen - 1] == '/');
			if (!rest[0]) {
				snprintf(native_out, cap, "%s", drives_copy[i].native);
			} else {
				snprintf(native_out, cap, "%s%s%s", drives_copy[i].native, has_sep ? "" : "/", rest);
			}
			return 2;
		}
	}
	return 0;
}

static bool native_is_dir(const char *native_path)
{
	if (!native_path || !native_path[0])
		return false;
	struct stat st;
	if (stat(native_path, &st) == 0)
		return S_ISDIR(st.st_mode);
	// Root drive like "usb0:/" may fail stat on some backends; check opendir
	DIR *d = opendir(native_path);
	if (d) {
		closedir(d);
		return true;
	}
	return false;
}

static void list_append(FtpClient *c, const char *fmt, ...)
{
	if (!c->list_buf || c->list_len + 2 >= FTP_LIST_CAP)
		return;
	va_list ap;
	va_start(ap, fmt);
	int w = vsnprintf(c->list_buf + c->list_len, FTP_LIST_CAP - c->list_len, fmt, ap);
	va_end(ap);
	if (w > 0) {
		if (c->list_len + (size_t)w >= FTP_LIST_CAP)
			c->list_len = FTP_LIST_CAP - 1;
		else
			c->list_len += (size_t)w;
	}
}

static void build_directory_listing(FtpServer *srv, FtpClient *c, const char *vpath, bool mlsd, bool names_only)
{
	c->list_len = 0;
	c->list_sent = 0;
	if (!c->list_buf)
		return;

	char native[FTP_MAX_PATH];
	int kind = resolve_native_path(srv, vpath, native, sizeof(native));

	if (kind == 1) {
		// Virtual root "/": list all detected drives
		FtpDriveMap drives_copy[FTP_MAX_DRIVES];
		int dcount = 0;
		pthread_mutex_lock(&srv->lock);
		dcount = srv->drive_count;
		memcpy(drives_copy, srv->drives, (size_t)dcount * sizeof(FtpDriveMap));
		pthread_mutex_unlock(&srv->lock);

		for (int i = 0; i < dcount; i++) {
			if (names_only)
				list_append(c, "%s\r\n", drives_copy[i].label);
			else if (mlsd)
				list_append(c, "type=dir;modify=20260101000000; %s\r\n", drives_copy[i].label);
			else
				list_append(c, "drwxr-xr-x 1 xbox xbox 0 Jan 01 00:00 %s\r\n", drives_copy[i].label);
		}
		return;
	}

	if (kind != 2)
		return;

	DIR *d = opendir(native);
	if (!d)
		return;

	size_t nlen = strlen(native);
	bool has_sep = (nlen > 0 && native[nlen - 1] == '/');

	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
			continue;
		char full[FTP_MAX_PATH];
		snprintf(full, sizeof(full), "%s%s%s", native, has_sep ? "" : "/", de->d_name);

		struct stat st;
		memset(&st, 0, sizeof(st));
		bool is_dir = false;
		uint64_t fsize = 0;
		if (stat(full, &st) == 0) {
			is_dir = S_ISDIR(st.st_mode);
			fsize = is_dir ? 0 : (uint64_t)st.st_size;
		} else if (de->d_type == DT_DIR) {
			is_dir = true;
		}

		if (names_only) {
			list_append(c, "%s\r\n", de->d_name);
		} else if (mlsd) {
			if (is_dir)
				list_append(c, "type=dir;modify=20260101000000; %s\r\n", de->d_name);
			else
				list_append(c, "type=file;size=%llu;modify=20260101000000; %s\r\n",
					(unsigned long long)fsize, de->d_name);
		} else {
			list_append(c, "%crwxr-xr-x 1 xbox xbox %10llu Jan 01 00:00 %s\r\n",
				is_dir ? 'd' : '-', (unsigned long long)fsize, de->d_name);
		}
	}
	closedir(d);
}

static bool open_data_connection(FtpClient *c)
{
	if (c->data_fd >= 0)
		return true;

	if (c->pasv_listen_fd >= 0) {
		// Wait briefly for client to complete PASV TCP connect if not yet accepted
		struct pollfd pfd = { .fd = c->pasv_listen_fd, .events = POLLIN, .revents = 0 };
		if (poll(&pfd, 1, 1500) > 0 && (pfd.revents & POLLIN)) {
			struct sockaddr_in peer;
			socklen_t plen = sizeof(peer);
			int dfd = accept(c->pasv_listen_fd, (struct sockaddr *)&peer, &plen);
			if (dfd >= 0) {
				set_nonblock(dfd);
				c->data_fd = dfd;
				close(c->pasv_listen_fd);
				c->pasv_listen_fd = -1;
				return true;
			}
		}
		return false;
	}

	if (c->has_port_peer) {
		int dfd = socket(AF_INET, SOCK_STREAM, 0);
		if (dfd < 0)
			return false;
		if (connect(dfd, (const struct sockaddr *)&c->port_peer, sizeof(c->port_peer)) != 0) {
			close(dfd);
			return false;
		}
		set_nonblock(dfd);
		c->data_fd = dfd;
		c->has_port_peer = false;
		return true;
	}

	return false;
}

static bool setup_pasv_listener(FtpServer *srv, FtpClient *c, uint32_t *out_ip_be, uint16_t *out_port)
{
	close_data_channel(c);

	int lfd = socket(AF_INET, SOCK_STREAM, 0);
	if (lfd < 0)
		return false;

	int reuse = 1;
	(void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);

	uint16_t chosen_port = 0;
	for (int tries = 0; tries < 40; tries++) {
		uint16_t cand = srv->next_pasv_port++;
		if (srv->next_pasv_port > FTP_PASV_PORT_MAX)
			srv->next_pasv_port = FTP_PASV_PORT_MIN;
		addr.sin_port = htons(cand);
		if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
			chosen_port = cand;
			break;
		}
	}
	if (chosen_port == 0) {
		addr.sin_port = 0;
		if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
			close(lfd);
			return false;
		}
		socklen_t alen = sizeof(addr);
		if (getsockname(lfd, (struct sockaddr *)&addr, &alen) == 0)
			chosen_port = ntohs(addr.sin_port);
	}

	if (chosen_port == 0 || listen(lfd, 1) != 0) {
		close(lfd);
		return false;
	}
	set_nonblock(lfd);
	c->pasv_listen_fd = lfd;

	// Discover local IP from control socket first, fallback to server IP
	uint32_t ip_be = 0;
	struct sockaddr_in local_sa;
	socklen_t llen = sizeof(local_sa);
	if (getsockname(c->ctrl_fd, (struct sockaddr *)&local_sa, &llen) == 0 && local_sa.sin_addr.s_addr != 0) {
		ip_be = local_sa.sin_addr.s_addr;
	} else {
		pthread_mutex_lock(&srv->lock);
		ip_be = srv->ip_be;
		pthread_mutex_unlock(&srv->lock);
	}

	*out_ip_be = ip_be;
	*out_port = chosen_port;
	return true;
}

static void record_upload_complete(FtpServer *srv, const char *native_path, const char *file_name, uint64_t bytes)
{
	bool is_img = metadata_is_image_filename(file_name);
	pthread_mutex_lock(&srv->lock);
	srv->files_uploaded++;
	srv->upload_seq++;
	srv->total_bytes_rx += bytes;
	if (is_img)
		srv->image_upload_seq++;
	snprintf(srv->last_uploaded_name, sizeof(srv->last_uploaded_name), "%s", file_name);
	snprintf(srv->last_uploaded_path, sizeof(srv->last_uploaded_path), "%s", native_path);
	pthread_mutex_unlock(&srv->lock);
}

static void record_fs_change(FtpServer *srv)
{
	pthread_mutex_lock(&srv->lock);
	srv->upload_seq++;
	pthread_mutex_unlock(&srv->lock);
}

static void handle_ftp_command(FtpServer *srv, FtpClient *c, char *line)
{
	size_t len = strlen(line);
	while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n'))
		line[--len] = '\0';
	if (len == 0)
		return;

	char cmd[16];
	size_t ci = 0;
	const char *p = line;
	while (*p && *p != ' ' && ci + 1 < sizeof(cmd))
		cmd[ci++] = (char)toupper((unsigned char)*p++);
	cmd[ci] = '\0';
	while (*p == ' ')
		p++;
	const char *arg = p;

	if (strcmp(cmd, "USER") == 0) {
		replyf(c, "331 Usuario aceito, envie a senha (ou enter).\r\n");
	} else if (strcmp(cmd, "PASS") == 0) {
		c->logged_in = true;
		replyf(c, "230 Conectado ao Celestrino 360!\r\n");
	} else if (strcmp(cmd, "SYST") == 0) {
		replyf(c, "215 UNIX Type: L8\r\n");
	} else if (strcmp(cmd, "FEAT") == 0) {
		replyf(c, "211-Features:\r\n UTF8\r\n SIZE\r\n REST STREAM\r\n PASV\r\n EPSV\r\n MLST type*;size*;modify*;\r\n MLSD\r\n211 End\r\n");
	} else if (strcmp(cmd, "OPTS") == 0) {
		replyf(c, "200 OK\r\n");
	} else if (strcmp(cmd, "NOOP") == 0) {
		replyf(c, "200 OK\r\n");
	} else if (strcmp(cmd, "TYPE") == 0 || strcmp(cmd, "MODE") == 0 || strcmp(cmd, "STRU") == 0) {
		replyf(c, "200 OK\r\n");
	} else if (strcmp(cmd, "PWD") == 0 || strcmp(cmd, "XPWD") == 0) {
		replyf(c, "257 \"%s\" is current directory.\r\n", c->cwd);
	} else if (strcmp(cmd, "CWD") == 0) {
		char vpath[FTP_MAX_PATH];
		char native[FTP_MAX_PATH];
		normalize_virtual_path(c->cwd, arg, vpath, sizeof(vpath));
		int kind = resolve_native_path(srv, vpath, native, sizeof(native));
		if (kind == 1 || (kind == 2 && native_is_dir(native))) {
			snprintf(c->cwd, sizeof(c->cwd), "%s", vpath);
			replyf(c, "250 Directory changed to %s\r\n", c->cwd);
		} else {
			replyf(c, "550 Directory not found.\r\n");
		}
	} else if (strcmp(cmd, "CDUP") == 0 || strcmp(cmd, "XCUP") == 0) {
		char vpath[FTP_MAX_PATH];
		normalize_virtual_path(c->cwd, "..", vpath, sizeof(vpath));
		snprintf(c->cwd, sizeof(c->cwd), "%s", vpath);
		replyf(c, "250 Directory changed to %s\r\n", c->cwd);
	} else if (strcmp(cmd, "PASV") == 0) {
		uint32_t ip_be = 0;
		uint16_t port = 0;
		if (setup_pasv_listener(srv, c, &ip_be, &port)) {
			const uint8_t *b = (const uint8_t *)&ip_be;
			replyf(c, "227 Entering Passive Mode (%u,%u,%u,%u,%u,%u).\r\n",
				b[0], b[1], b[2], b[3], (unsigned)(port >> 8), (unsigned)(port & 0xFF));
		} else {
			replyf(c, "425 Cannot open passive connection.\r\n");
		}
	} else if (strcmp(cmd, "EPSV") == 0) {
		uint32_t ip_be = 0;
		uint16_t port = 0;
		if (setup_pasv_listener(srv, c, &ip_be, &port)) {
			replyf(c, "229 Entering Extended Passive Mode (|||%u|)\r\n", (unsigned)port);
		} else {
			replyf(c, "425 Cannot open passive connection.\r\n");
		}
	} else if (strcmp(cmd, "PORT") == 0) {
		unsigned h1, h2, h3, h4, p1, p2;
		if (sscanf(arg, "%u,%u,%u,%u,%u,%u", &h1, &h2, &h3, &h4, &p1, &p2) == 6) {
			close_data_channel(c);
			memset(&c->port_peer, 0, sizeof(c->port_peer));
			c->port_peer.sin_family = AF_INET;
			uint8_t ipb[4] = { (uint8_t)h1, (uint8_t)h2, (uint8_t)h3, (uint8_t)h4 };
			memcpy(&c->port_peer.sin_addr.s_addr, ipb, 4);
			c->port_peer.sin_port = htons((uint16_t)((p1 << 8) | p2));
			c->has_port_peer = true;
			replyf(c, "200 PORT command successful.\r\n");
		} else {
			replyf(c, "501 Syntax error in PORT.\r\n");
		}
	} else if (strcmp(cmd, "REST") == 0) {
		c->rest_offset = (uint64_t)strtoull(arg, NULL, 10);
		replyf(c, "350 Restarting at %llu.\r\n", (unsigned long long)c->rest_offset);
	} else if (strcmp(cmd, "SIZE") == 0) {
		char vpath[FTP_MAX_PATH], native[FTP_MAX_PATH];
		normalize_virtual_path(c->cwd, arg, vpath, sizeof(vpath));
		struct stat st;
		if (resolve_native_path(srv, vpath, native, sizeof(native)) == 2 && stat(native, &st) == 0 && !S_ISDIR(st.st_mode))
			replyf(c, "213 %llu\r\n", (unsigned long long)st.st_size);
		else
			replyf(c, "550 File not found.\r\n");
	} else if (strcmp(cmd, "MDTM") == 0) {
		char vpath[FTP_MAX_PATH], native[FTP_MAX_PATH];
		normalize_virtual_path(c->cwd, arg, vpath, sizeof(vpath));
		struct stat st;
		if (resolve_native_path(srv, vpath, native, sizeof(native)) == 2 && stat(native, &st) == 0)
			replyf(c, "213 20260101000000\r\n");
		else
			replyf(c, "550 File not found.\r\n");
	} else if (strcmp(cmd, "MLST") == 0) {
		char vpath[FTP_MAX_PATH], native[FTP_MAX_PATH];
		normalize_virtual_path(c->cwd, arg[0] ? arg : c->cwd, vpath, sizeof(vpath));
		int kind = resolve_native_path(srv, vpath, native, sizeof(native));
		struct stat st;
		if (kind == 1) {
			replyf(c, "250-Listing /\r\n type=dir;modify=20260101000000; /\r\n250 End\r\n");
		} else if (kind == 2 && stat(native, &st) == 0) {
			bool is_dir = S_ISDIR(st.st_mode);
			replyf(c, "250-Listing %s\r\n type=%s;size=%llu;modify=20260101000000; %s\r\n250 End\r\n",
				vpath, is_dir ? "dir" : "file", is_dir ? 0ULL : (unsigned long long)st.st_size, vpath);
		} else {
			replyf(c, "550 Not found.\r\n");
		}
	} else if (strcmp(cmd, "LIST") == 0 || strcmp(cmd, "NLST") == 0 || strcmp(cmd, "MLSD") == 0) {
		bool is_mlsd = (strcmp(cmd, "MLSD") == 0);
		bool is_nlst = (strcmp(cmd, "NLST") == 0);
		// Skip optional flags like "-la" in LIST
		const char *target = arg;
		while (*target == '-') {
			while (*target && *target != ' ') target++;
			while (*target == ' ') target++;
		}
		char vpath[FTP_MAX_PATH];
		normalize_virtual_path(c->cwd, target[0] ? target : c->cwd, vpath, sizeof(vpath));
		if (!open_data_connection(c)) {
			replyf(c, "425 Use PASV or PORT first.\r\n");
			return;
		}
		build_directory_listing(srv, c, vpath, is_mlsd, is_nlst);
		c->data_mode = DATA_LIST;
		replyf(c, "150 Opening data connection for directory list.\r\n");
	} else if (strcmp(cmd, "STOR") == 0 || strcmp(cmd, "APPE") == 0) {
		char vpath[FTP_MAX_PATH], native[FTP_MAX_PATH];
		normalize_virtual_path(c->cwd, arg, vpath, sizeof(vpath));
		if (resolve_native_path(srv, vpath, native, sizeof(native)) != 2) {
			replyf(c, "550 Choose a drive folder (e.g. /USB1) first.\r\n");
			return;
		}
		int flags = O_WRONLY | O_CREAT;
		if (strcmp(cmd, "APPE") == 0)
			flags |= O_APPEND;
		else if (c->rest_offset == 0)
			flags |= O_TRUNC;
		int fd = open(native, flags, 0666);
		if (fd < 0) {
			replyf(c, "550 Cannot create file.\r\n");
			return;
		}
		if (c->rest_offset > 0) {
			lseek(fd, (off_t)c->rest_offset, SEEK_SET);
			c->rest_offset = 0;
		}
		if (!open_data_connection(c)) {
			close(fd);
			replyf(c, "425 Use PASV or PORT first.\r\n");
			return;
		}
		c->file_fd = fd;
		c->data_mode = DATA_STOR;
		c->xfer_bytes = 0;
		snprintf(c->active_native_path, sizeof(c->active_native_path), "%s", native);
		const char *sl = strrchr(vpath, '/');
		snprintf(c->active_file_name, sizeof(c->active_file_name), "%s", sl ? (sl + 1) : vpath);
		replyf(c, "150 Opening binary connection for %s.\r\n", c->active_file_name);
	} else if (strcmp(cmd, "RETR") == 0) {
		char vpath[FTP_MAX_PATH], native[FTP_MAX_PATH];
		normalize_virtual_path(c->cwd, arg, vpath, sizeof(vpath));
		if (resolve_native_path(srv, vpath, native, sizeof(native)) != 2) {
			replyf(c, "550 File not found.\r\n");
			return;
		}
		int fd = open(native, O_RDONLY);
		if (fd < 0) {
			replyf(c, "550 Cannot open file.\r\n");
			return;
		}
		if (c->rest_offset > 0) {
			lseek(fd, (off_t)c->rest_offset, SEEK_SET);
			c->rest_offset = 0;
		}
		if (!open_data_connection(c)) {
			close(fd);
			replyf(c, "425 Use PASV or PORT first.\r\n");
			return;
		}
		c->file_fd = fd;
		c->data_mode = DATA_RETR;
		c->io_len = 0;
		c->io_off = 0;
		replyf(c, "150 Opening binary connection for download.\r\n");
	} else if (strcmp(cmd, "MKD") == 0 || strcmp(cmd, "XMKD") == 0) {
		char vpath[FTP_MAX_PATH], native[FTP_MAX_PATH];
		normalize_virtual_path(c->cwd, arg, vpath, sizeof(vpath));
		if (resolve_native_path(srv, vpath, native, sizeof(native)) == 2 && mkdir(native, 0777) == 0) {
			record_fs_change(srv);
			replyf(c, "257 \"%s\" created.\r\n", vpath);
		} else {
			replyf(c, "550 Could not create directory.\r\n");
		}
	} else if (strcmp(cmd, "RMD") == 0 || strcmp(cmd, "XRMD") == 0) {
		char vpath[FTP_MAX_PATH], native[FTP_MAX_PATH];
		normalize_virtual_path(c->cwd, arg, vpath, sizeof(vpath));
		if (resolve_native_path(srv, vpath, native, sizeof(native)) == 2 && rmdir(native) == 0) {
			record_fs_change(srv);
			replyf(c, "250 Directory removed.\r\n");
		} else {
			replyf(c, "550 Could not remove directory.\r\n");
		}
	} else if (strcmp(cmd, "DELE") == 0) {
		char vpath[FTP_MAX_PATH], native[FTP_MAX_PATH];
		normalize_virtual_path(c->cwd, arg, vpath, sizeof(vpath));
		if (resolve_native_path(srv, vpath, native, sizeof(native)) == 2 && unlink(native) == 0) {
			record_fs_change(srv);
			replyf(c, "250 File deleted.\r\n");
		} else {
			replyf(c, "550 Could not delete file.\r\n");
		}
	} else if (strcmp(cmd, "RNFR") == 0) {
		char vpath[FTP_MAX_PATH], native[FTP_MAX_PATH];
		normalize_virtual_path(c->cwd, arg, vpath, sizeof(vpath));
		struct stat st;
		if (resolve_native_path(srv, vpath, native, sizeof(native)) == 2 && stat(native, &st) == 0) {
			snprintf(c->rename_from, sizeof(c->rename_from), "%s", native);
			replyf(c, "350 Ready for RNTO.\r\n");
		} else {
			c->rename_from[0] = '\0';
			replyf(c, "550 Source not found.\r\n");
		}
	} else if (strcmp(cmd, "RNTO") == 0) {
		char vpath[FTP_MAX_PATH], native[FTP_MAX_PATH];
		normalize_virtual_path(c->cwd, arg, vpath, sizeof(vpath));
		if (c->rename_from[0] && resolve_native_path(srv, vpath, native, sizeof(native)) == 2 &&
		    rename(c->rename_from, native) == 0) {
			c->rename_from[0] = '\0';
			record_fs_change(srv);
			replyf(c, "250 Renamed successfully.\r\n");
		} else {
			c->rename_from[0] = '\0';
			replyf(c, "550 Rename failed.\r\n");
		}
	} else if (strcmp(cmd, "ABOR") == 0) {
		close_data_channel(c);
		replyf(c, "226 Transfer aborted.\r\n");
	} else if (strcmp(cmd, "QUIT") == 0) {
		replyf(c, "221 Goodbye.\r\n");
		client_reset(c);
	} else {
		replyf(c, "502 Command not implemented.\r\n");
	}
}

static void step_client_ctrl(FtpServer *srv, FtpClient *c)
{
	if (!c->active || c->ctrl_fd < 0)
		return;
	if (c->cmd_len >= FTP_CMD_BUF - 2)
		c->cmd_len = 0;

	ssize_t n = recv(c->ctrl_fd, c->cmd_buf + c->cmd_len, FTP_CMD_BUF - 1 - c->cmd_len, 0);
	if (n == 0) {
		client_reset(c);
		return;
	}
	if (n < 0) {
		if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
			client_reset(c);
		return;
	}
	c->cmd_len += (size_t)n;
	c->cmd_buf[c->cmd_len] = '\0';

	char *nl;
	while (c->active && (nl = strchr(c->cmd_buf, '\n')) != NULL) {
		size_t line_len = (size_t)(nl - c->cmd_buf) + 1;
		char line[FTP_CMD_BUF];
		if (line_len >= sizeof(line))
			line_len = sizeof(line) - 1;
		memcpy(line, c->cmd_buf, line_len);
		line[line_len] = '\0';

		size_t rem = c->cmd_len - line_len;
		memmove(c->cmd_buf, c->cmd_buf + line_len, rem);
		c->cmd_len = rem;
		c->cmd_buf[c->cmd_len] = '\0';

		handle_ftp_command(srv, c, line);
	}
}

static void step_client_data(FtpServer *srv, FtpClient *c)
{
	if (!c->active || c->data_fd < 0 || c->data_mode == DATA_NONE)
		return;

	if (c->data_mode == DATA_LIST) {
		while (c->list_sent < c->list_len) {
			ssize_t n = send(c->data_fd, c->list_buf + c->list_sent, c->list_len - c->list_sent, 0);
			if (n > 0) {
				c->list_sent += (size_t)n;
			} else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
				return;
			} else {
				close_data_channel(c);
				replyf(c, "426 Connection closed; transfer aborted.\r\n");
				return;
			}
		}
		close_data_channel(c);
		replyf(c, "226 Directory listing sent.\r\n");
	} else if (c->data_mode == DATA_STOR) {
		for (int chunk = 0; chunk < 4; chunk++) {
			ssize_t n = recv(c->data_fd, c->io_buf, FTP_IO_BUF, 0);
			if (n > 0) {
				ssize_t off = 0;
				while (off < n) {
					ssize_t w = write(c->file_fd, c->io_buf + off, (size_t)(n - off));
					if (w <= 0) {
						close_data_channel(c);
						replyf(c, "451 Write error on USB/HDD.\r\n");
						return;
					}
					off += w;
				}
				c->xfer_bytes += (uint64_t)n;
			} else if (n == 0) {
				char done_path[FTP_MAX_PATH];
				char done_name[96];
				uint64_t done_bytes = c->xfer_bytes;
				snprintf(done_path, sizeof(done_path), "%s", c->active_native_path);
				snprintf(done_name, sizeof(done_name), "%s", c->active_file_name);
				close_data_channel(c);
				record_upload_complete(srv, done_path, done_name, done_bytes);
				replyf(c, "226 Transfer complete.\r\n");
				return;
			} else {
				if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
					return;
				close_data_channel(c);
				replyf(c, "426 Connection reset during upload.\r\n");
				return;
			}
		}
	} else if (c->data_mode == DATA_RETR) {
		for (int chunk = 0; chunk < 4; chunk++) {
			if (c->io_off >= c->io_len) {
				ssize_t r = read(c->file_fd, c->io_buf, FTP_IO_BUF);
				if (r == 0) {
					close_data_channel(c);
					replyf(c, "226 Transfer complete.\r\n");
					return;
				}
				if (r < 0) {
					close_data_channel(c);
					replyf(c, "451 Read error.\r\n");
					return;
				}
				c->io_len = (size_t)r;
				c->io_off = 0;
			}
			ssize_t s = send(c->data_fd, c->io_buf + c->io_off, c->io_len - c->io_off, 0);
			if (s > 0) {
				c->io_off += (size_t)s;
			} else if (s < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
				return;
			} else {
				close_data_channel(c);
				replyf(c, "426 Connection closed during download.\r\n");
				return;
			}
		}
	}
}

static void ftp_run_loop(FtpServer *srv)
{
	int tick = 0;
	refresh_network_info(srv);
	update_status_summary(srv);

	while (srv->running) {
		if ((tick++ % 20) == 0) {
			refresh_network_info(srv);
			update_status_summary(srv);
		}

		struct pollfd pfds[1 + FTP_MAX_CLIENTS * 3];
		int pmap_client[1 + FTP_MAX_CLIENTS * 3];
		int pmap_kind[1 + FTP_MAX_CLIENTS * 3]; // 0=listen, 1=ctrl, 2=pasv, 3=data
		nfds_t nfds = 0;

		if (srv->listen_fd >= 0) {
			pfds[nfds].fd = srv->listen_fd;
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			pmap_client[nfds] = -1;
			pmap_kind[nfds] = 0;
			nfds++;
		}

		for (int i = 0; i < FTP_MAX_CLIENTS; i++) {
			FtpClient *c = &srv->clients[i];
			if (!c->active)
				continue;
			if (c->ctrl_fd >= 0) {
				pfds[nfds].fd = c->ctrl_fd;
				pfds[nfds].events = POLLIN;
				pfds[nfds].revents = 0;
				pmap_client[nfds] = i;
				pmap_kind[nfds] = 1;
				nfds++;
			}
			if (c->pasv_listen_fd >= 0) {
				pfds[nfds].fd = c->pasv_listen_fd;
				pfds[nfds].events = POLLIN;
				pfds[nfds].revents = 0;
				pmap_client[nfds] = i;
				pmap_kind[nfds] = 2;
				nfds++;
			}
			if (c->data_fd >= 0 && c->data_mode != DATA_NONE) {
				pfds[nfds].fd = c->data_fd;
				pfds[nfds].events = (c->data_mode == DATA_STOR) ? POLLIN : POLLOUT;
				pfds[nfds].revents = 0;
				pmap_client[nfds] = i;
				pmap_kind[nfds] = 3;
				nfds++;
			}
		}

		int pr = poll(pfds, nfds, 50);
		if (pr <= 0)
			continue;

		for (nfds_t k = 0; k < nfds; k++) {
			if (pfds[k].revents == 0)
				continue;

			int kind = pmap_kind[k];
			if (kind == 0 && (pfds[k].revents & POLLIN)) {
				struct sockaddr_in peer;
				socklen_t plen = sizeof(peer);
				int cfd = accept(srv->listen_fd, (struct sockaddr *)&peer, &plen);
				if (cfd >= 0) {
					int slot = -1;
					for (int i = 0; i < FTP_MAX_CLIENTS; i++) {
						if (!srv->clients[i].active) {
							slot = i;
							break;
						}
					}
					if (slot < 0) {
						send_all_reply(cfd, "421 Too many connections.\r\n");
						close(cfd);
					} else {
						set_nonblock(cfd);
						FtpClient *c = &srv->clients[slot];
						client_reset(c);
						c->active = true;
						c->ctrl_fd = cfd;
						replyf(c, "220 Celestrino 360 FTP Pronto.\r\n");
						update_status_summary(srv);
					}
				}
			} else if (kind == 1) {
				FtpClient *c = &srv->clients[pmap_client[k]];
				if (pfds[k].revents & (POLLERR | POLLHUP | POLLNVAL))
					client_reset(c);
				else if (pfds[k].revents & POLLIN)
					step_client_ctrl(srv, c);
				update_status_summary(srv);
			} else if (kind == 2) {
				FtpClient *c = &srv->clients[pmap_client[k]];
				if (c->active && c->pasv_listen_fd >= 0 && (pfds[k].revents & POLLIN)) {
					struct sockaddr_in peer;
					socklen_t plen = sizeof(peer);
					int dfd = accept(c->pasv_listen_fd, (struct sockaddr *)&peer, &plen);
					if (dfd >= 0) {
						set_nonblock(dfd);
						c->data_fd = dfd;
						close(c->pasv_listen_fd);
						c->pasv_listen_fd = -1;
					}
				}
			} else if (kind == 3) {
				FtpClient *c = &srv->clients[pmap_client[k]];
				if (c->active && c->data_fd >= 0) {
					if (pfds[k].revents & (POLLERR | POLLNVAL)) {
						close_data_channel(c);
						replyf(c, "426 Data connection error.\r\n");
					} else {
						step_client_data(srv, c);
					}
					update_status_summary(srv);
				}
			}
		}
	}

	for (int i = 0; i < FTP_MAX_CLIENTS; i++)
		client_reset(&srv->clients[i]);
	if (srv->listen_fd >= 0) {
		close(srv->listen_fd);
		srv->listen_fd = -1;
	}
	update_status_summary(srv);
}

#ifndef WAVE360_HOST_TEST
static uint32_t ftp_thread_entry(void *ctx)
{
	ftp_run_loop((FtpServer *)ctx);
	return 0;
}
#else
static void *ftp_thread_entry(void *ctx)
{
	ftp_run_loop((FtpServer *)ctx);
	return NULL;
}
#endif

FtpServer *ftp_server_create(void)
{
	FtpServer *srv = (FtpServer *)calloc(1, sizeof(FtpServer));
	if (!srv)
		return NULL;
	srv->listen_fd = -1;
	srv->next_pasv_port = FTP_PASV_PORT_MIN;
	pthread_mutex_init(&srv->lock, NULL);
	snprintf(srv->status_text, sizeof(srv->status_text), "Desligado");

	for (int i = 0; i < FTP_MAX_CLIENTS; i++) {
		srv->clients[i].ctrl_fd = -1;
		srv->clients[i].pasv_listen_fd = -1;
		srv->clients[i].data_fd = -1;
		srv->clients[i].file_fd = -1;
		srv->clients[i].cwd[0] = '/';
		srv->clients[i].list_buf = (char *)malloc(FTP_LIST_CAP);
		srv->clients[i].io_buf = (uint8_t *)malloc(FTP_IO_BUF);
		if (!srv->clients[i].list_buf || !srv->clients[i].io_buf) {
			ftp_server_destroy(srv);
			return NULL;
		}
	}
	return srv;
}

void ftp_server_destroy(FtpServer *srv)
{
	if (!srv)
		return;
	ftp_server_stop(srv);
	for (int i = 0; i < FTP_MAX_CLIENTS; i++) {
		free(srv->clients[i].list_buf);
		free(srv->clients[i].io_buf);
	}
	pthread_mutex_destroy(&srv->lock);
	free(srv);
}

void ftp_server_set_drives(FtpServer *srv, const FtpDriveMap *drives, int count)
{
	if (!srv)
		return;
	if (count < 0) count = 0;
	if (count > FTP_MAX_DRIVES) count = FTP_MAX_DRIVES;
	pthread_mutex_lock(&srv->lock);
	srv->drive_count = count;
	if (drives && count > 0)
		memcpy(srv->drives, drives, (size_t)count * sizeof(FtpDriveMap));
	pthread_mutex_unlock(&srv->lock);
}

bool ftp_server_start(FtpServer *srv, uint16_t preferred_port)
{
	if (!srv)
		return false;
	if (srv->running)
		return true;

	uint16_t ports[6] = { preferred_port ? preferred_port : 21, 2121, 2122, 2123, 2124, 2125 };
	int lfd = -1;
	uint16_t bound = 0;

	for (int i = 0; i < 6; i++) {
		int fd = socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0)
			continue;
		int reuse = 1;
		(void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
		struct sockaddr_in addr;
		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_ANY);
		addr.sin_port = htons(ports[i]);
		if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(fd, 4) == 0) {
			set_nonblock(fd);
			lfd = fd;
			bound = ports[i];
			break;
		}
		close(fd);
	}

	if (lfd < 0) {
		pthread_mutex_lock(&srv->lock);
		snprintf(srv->status_text, sizeof(srv->status_text), "Erro ao abrir porta FTP");
		pthread_mutex_unlock(&srv->lock);
		return false;
	}

	srv->listen_fd = lfd;
	srv->bound_port = bound;
	srv->preferred_port = preferred_port;
	srv->running = 1;
	refresh_network_info(srv);
	update_status_summary(srv);

#ifndef WAVE360_HOST_TEST
	// Run FTP I/O thread on Core 2 thread 1 (HW thread 5), keeping UI (0), Audio Feeder (2), Decoder (4) untouched
	NTSTATUS st = xsdk_thread_create_on(&srv->thread_handle, 128 * 1024, ftp_thread_entry, srv, 5);
	if (!NT_SUCCESS(st)) {
		srv->running = 0;
		close(srv->listen_fd);
		srv->listen_fd = -1;
		return false;
	}
#else
	if (pthread_create(&srv->thread_handle, NULL, ftp_thread_entry, srv) != 0) {
		srv->running = 0;
		close(srv->listen_fd);
		srv->listen_fd = -1;
		return false;
	}
	srv->thread_started = true;
#endif
	return true;
}

void ftp_server_stop(FtpServer *srv)
{
	if (!srv || !srv->running)
		return;
	srv->running = 0;
#ifndef WAVE360_HOST_TEST
	if (srv->thread_handle) {
		NtWaitForSingleObjectEx(srv->thread_handle, 0, 0, NULL);
		NtClose(srv->thread_handle);
		srv->thread_handle = 0;
	}
#else
	if (srv->thread_started) {
		pthread_join(srv->thread_handle, NULL);
		srv->thread_started = false;
	}
#endif
	if (srv->listen_fd >= 0) {
		close(srv->listen_fd);
		srv->listen_fd = -1;
	}
	pthread_mutex_lock(&srv->lock);
	srv->active_clients = 0;
	srv->transferring = false;
	snprintf(srv->status_text, sizeof(srv->status_text), "Desligado");
	pthread_mutex_unlock(&srv->lock);
}

bool ftp_server_is_running(const FtpServer *srv)
{
	return srv && srv->running != 0;
}

void ftp_server_get_snapshot(FtpServer *srv, FtpSnapshot *out)
{
	if (!out)
		return;
	memset(out, 0, sizeof(*out));
	if (!srv) {
		snprintf(out->status_text, sizeof(out->status_text), "Desligado");
		return;
	}
	pthread_mutex_lock(&srv->lock);
	out->running = (srv->running != 0);
	out->link_up = srv->link_up;
	out->has_ip = srv->has_ip;
	snprintf(out->ip_str, sizeof(out->ip_str), "%s", srv->ip_str);
	out->port = srv->bound_port;
	out->active_clients = srv->active_clients;
	out->transferring = srv->transferring;
	out->files_uploaded = srv->files_uploaded;
	out->upload_seq = srv->upload_seq;
	out->image_upload_seq = srv->image_upload_seq;
	out->total_bytes_rx = srv->total_bytes_rx;
	snprintf(out->last_uploaded_name, sizeof(out->last_uploaded_name), "%s", srv->last_uploaded_name);
	snprintf(out->last_uploaded_path, sizeof(out->last_uploaded_path), "%s", srv->last_uploaded_path);
	snprintf(out->status_text, sizeof(out->status_text), "%s", srv->status_text);
	pthread_mutex_unlock(&srv->lock);
}
