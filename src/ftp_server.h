#ifndef WAVE360_FTP_SERVER_H
#define WAVE360_FTP_SERVER_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
	FTP_MAX_DRIVES = 6,
	FTP_MAX_PATH = 512,
};

typedef struct {
	char label[24];  // Virtual folder name at FTP root, e.g. "USB1", "HDD"
	char native[32]; // Native xsdk prefix, e.g. "usb0:/", "hdd:/"
} FtpDriveMap;

typedef struct {
	bool running;
	bool link_up;
	bool has_ip;
	char ip_str[32];
	uint16_t port;
	int active_clients;
	bool transferring;
	uint32_t files_uploaded;
	uint32_t upload_seq;
	uint32_t image_upload_seq;
	uint64_t total_bytes_rx;
	char last_uploaded_name[96];
	char last_uploaded_path[256];
	char status_text[96];
} FtpSnapshot;

typedef struct FtpServer FtpServer;

FtpServer *ftp_server_create(void);
void ftp_server_destroy(FtpServer *srv);

// Register currently mounted drives exposed at FTP root "/"
void ftp_server_set_drives(FtpServer *srv, const FtpDriveMap *drives, int count);

// Start/stop the FTP server thread (tries preferred_port first, e.g. 21, then 2121..2125)
bool ftp_server_start(FtpServer *srv, uint16_t preferred_port);
void ftp_server_stop(FtpServer *srv);
bool ftp_server_is_running(const FtpServer *srv);

// Thread-safe snapshot for the 60 FPS UI
void ftp_server_get_snapshot(FtpServer *srv, FtpSnapshot *out);

#ifdef __cplusplus
}
#endif

#endif
