#include "http_server.h"
#include "vjlink_context.h"
#include <obs-module.h>
#include <util/platform.h>
#include <util/bmem.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
typedef SOCKET socket_t;
#define INVALID_SOCK INVALID_SOCKET
#define closesocket_fn closesocket
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/time.h>
typedef int socket_t;
#define INVALID_SOCK -1
#define closesocket_fn close
#endif

#include <util/platform.h>
#include <pthread.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <stdint.h>
#include <math.h>
#include <errno.h>

/*
 * Mini HTTP server - serves static files from the plugin data directory.
 * Single-threaded with select() for simplicity. Handles one request at a time.
 */

static volatile bool g_running = false;
static socket_t g_listen_sock = INVALID_SOCK;
static pthread_t g_server_thread;
static uint16_t g_port = 0;
static char g_webui_path[512] = {0};

#define MAX_LOGO_MESH_BYTES (16u + 50000u * 32u + 150000u * 4u)

struct logo_source_choice {
	obs_source_t *first;
	obs_source_t *active;
	size_t total_count;
	size_t active_count;
};

struct logo_apply_task {
	const char *path;
	bool success;
};

static bool find_logo_compositor(void *data, obs_source_t *source)
{
	struct logo_source_choice *choice = data;
	if (strcmp(obs_source_get_id(source), "vjlink_compositor_source") != 0)
		return true;
	choice->total_count++;
	if (!choice->first)
		choice->first = obs_source_get_ref(source);
	if (obs_source_active(source) || obs_source_showing(source)) {
		choice->active_count++;
		if (!choice->active)
			choice->active = obs_source_get_ref(source);
	}
	return true;
}

static void apply_logo_to_source(void *data)
{
	struct logo_apply_task *task = data;
	struct logo_source_choice choice = {0};
	obs_enum_sources(find_logo_compositor, &choice);
	obs_source_t *source = choice.active_count == 1 ? choice.active :
	                       choice.total_count == 1 ? choice.first : NULL;
	if (source) {
		obs_data_t *settings = obs_source_get_settings(source);
		if (settings) {
			obs_data_set_string(settings, "logo_mesh_path", task->path);
			obs_source_update(source, settings);
			obs_data_release(settings);
			task->success = true;
		}
	}
	if (choice.first) obs_source_release(choice.first);
	if (choice.active) obs_source_release(choice.active);
}

static bool ascii_header_equal(const char *a, const char *b, size_t length)
{
	for (size_t i = 0; i < length; ++i) {
		char ca = a[i], cb = b[i];
		if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
		if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
		if (ca != cb) return false;
	}
	return true;
}

static bool read_header(const char *begin, const char *end,
	                    const char *name, char *value, size_t capacity)
{
	size_t name_len = strlen(name);
	const char *line = begin;
	while (line < end) {
		const char *line_end = strstr(line, "\r\n");
		if (!line_end || line_end > end) break;
		if ((size_t)(line_end - line) > name_len &&
		    line[name_len] == ':' &&
		    ascii_header_equal(line, name, name_len)) {
			const char *start = line + name_len + 1;
			while (start < line_end && (*start == ' ' || *start == '\t')) start++;
			size_t length = (size_t)(line_end - start);
			while (length && (start[length - 1] == ' ' ||
			                  start[length - 1] == '\t')) length--;
			if (length >= capacity) return false;
			memcpy(value, start, length);
			value[length] = '\0';
			return true;
		}
		line = line_end + 2;
	}
	return false;
}

static bool valid_logo_mesh(const uint8_t *data, size_t length)
{
	if (length < 16 || memcmp(data, "VJMESH1\0", 8) != 0)
		return false;
	uint32_t vertex_count, index_count;
	memcpy(&vertex_count, data + 8, 4);
	memcpy(&index_count, data + 12, 4);
	if (!vertex_count || vertex_count > 50000 || !index_count ||
	    index_count > 150000 || index_count % 3)
		return false;
	size_t expected = 16u + (size_t)vertex_count * 32u +
	                  (size_t)index_count * 4u;
	if (length != expected) return false;
	for (size_t i = 0; i < (size_t)vertex_count * 8u; ++i) {
		float value;
		memcpy(&value, data + 16u + i * 4u, 4);
		if (!isfinite(value) || fabsf(value) > 10.0f) return false;
	}
	const uint8_t *index_data = data + 16u + (size_t)vertex_count * 32u;
	for (size_t i = 0; i < index_count; ++i) {
		uint32_t index;
		memcpy(&index, index_data + i * 4u, 4);
		if (index >= vertex_count) return false;
	}
	return true;
}

/* MIME type lookup */
static const char *get_mime_type(const char *path)
{
	const char *ext = strrchr(path, '.');
	if (!ext) return "application/octet-stream";
	if (strcmp(ext, ".html") == 0 || strcmp(ext, ".htm") == 0)
		return "text/html; charset=utf-8";
	if (strcmp(ext, ".css") == 0)
		return "text/css; charset=utf-8";
	if (strcmp(ext, ".js") == 0)
		return "application/javascript; charset=utf-8";
	if (strcmp(ext, ".json") == 0)
		return "application/json; charset=utf-8";
	if (strcmp(ext, ".png") == 0)
		return "image/png";
	if (strcmp(ext, ".jpg") == 0 || strcmp(ext, ".jpeg") == 0)
		return "image/jpeg";
	if (strcmp(ext, ".gif") == 0)
		return "image/gif";
	if (strcmp(ext, ".svg") == 0)
		return "image/svg+xml";
	if (strcmp(ext, ".ico") == 0)
		return "image/x-icon";
	if (strcmp(ext, ".woff2") == 0)
		return "font/woff2";
	return "application/octet-stream";
}

/* Send HTTP response */
static void send_response(socket_t client, int status, const char *status_text,
                           const char *content_type, const char *body,
                           size_t body_len)
{
	char header[512];
	int hlen = snprintf(header, sizeof(header),
		"HTTP/1.1 %d %s\r\n"
		"Content-Type: %s\r\n"
		"Content-Length: %zu\r\n"
		"Access-Control-Allow-Origin: *\r\n"
		"Connection: close\r\n"
		"\r\n",
		status, status_text, content_type, body_len);

	send(client, header, hlen, 0);
	if (body && body_len > 0) {
		size_t sent = 0;
		while (sent < body_len) {
			int chunk = (int)(body_len - sent);
			if (chunk > 8192) chunk = 8192;
			int n = send(client, body + sent, chunk, 0);
			if (n <= 0) break;
			sent += n;
		}
	}
}

/* Send 404 */
static void send_404(socket_t client)
{
	const char *body = "<h1>404 Not Found</h1>";
	send_response(client, 404, "Not Found", "text/html", body,
	              strlen(body));
}

/* Read file and send as response */
static void serve_file(socket_t client, const char *filepath)
{
	/* os_fopen: UTF-8 paths (non-ASCII install/user dirs on Windows) */
	FILE *f = os_fopen(filepath, "rb");
	if (!f) {
		send_404(client);
		return;
	}

	fseek(f, 0, SEEK_END);
	long fsize = ftell(f);
	fseek(f, 0, SEEK_SET);

	if (fsize <= 0 || fsize > 10 * 1024 * 1024) { /* max 10MB */
		fclose(f);
		send_404(client);
		return;
	}

	char *data = malloc(fsize);
	if (!data) {
		fclose(f);
		send_404(client);
		return;
	}

	size_t read = fread(data, 1, fsize, f);
	fclose(f);

	const char *mime = get_mime_type(filepath);
	send_response(client, 200, "OK", mime, data, read);
	free(data);
}

static void send_upload_error(socket_t client, int status,
	                          const char *status_text, const char *message)
{
	obs_data_t *json = obs_data_create();
	obs_data_set_bool(json, "success", false);
	obs_data_set_string(json, "error", message);
	const char *body = obs_data_get_json(json);
	send_response(client, status, status_text, "application/json",
	              body, strlen(body));
	obs_data_release(json);
}

static void handle_mesh_upload(socket_t client, char *header,
	                           size_t received, size_t capacity)
{
	char *header_end = strstr(header, "\r\n\r\n");
	while (!header_end && received + 1 < capacity) {
		int count = recv(client, header + received,
		                 (int)(capacity - received - 1), 0);
		if (count <= 0) break;
		received += (size_t)count;
		header[received] = '\0';
		header_end = strstr(header, "\r\n\r\n");
	}
	if (!header_end) {
		send_upload_error(client, 400, "Bad Request", "HTTP header incomplete");
		return;
	}
	char origin[128], type[64], length_text[32];
	if (!read_header(header, header_end, "Origin", origin, sizeof(origin)) ||
	    !read_header(header, header_end, "Content-Type", type, sizeof(type)) ||
	    !read_header(header, header_end, "Content-Length", length_text,
	                 sizeof(length_text))) {
		send_upload_error(client, 400, "Bad Request", "Required upload header missing");
		return;
	}
	char allowed_localhost[64], allowed_loopback[64];
	snprintf(allowed_localhost, sizeof(allowed_localhost),
	         "http://localhost:%u", g_port);
	snprintf(allowed_loopback, sizeof(allowed_loopback),
	         "http://127.0.0.1:%u", g_port);
	if ((strcmp(origin, allowed_localhost) != 0 &&
	     strcmp(origin, allowed_loopback) != 0) ||
	    strcmp(type, "application/octet-stream") != 0) {
		send_upload_error(client, 403, "Forbidden", "Upload origin or type rejected");
		return;
	}
	errno = 0;
	char *end = NULL;
	unsigned long long parsed = strtoull(length_text, &end, 10);
	if (errno || !end || *end || parsed < 16 ||
	    parsed > MAX_LOGO_MESH_BYTES) {
		send_upload_error(client, 413, "Content Too Large", "Invalid mesh length");
		return;
	}
	size_t length = (size_t)parsed;
	uint8_t *bytes = malloc(length);
	if (!bytes) {
		send_upload_error(client, 500, "Internal Server Error", "Out of memory");
		return;
	}
	char *body = header_end + 4;
	size_t initial = received - (size_t)(body - header);
	if (initial > length) {
		free(bytes);
		send_upload_error(client, 400, "Bad Request", "Extra upload bytes");
		return;
	}
	memcpy(bytes, body, initial);
	size_t filled = initial;
	while (filled < length) {
		int chunk = (int)(length - filled);
		if (chunk > 8192) chunk = 8192;
		int count = recv(client, (char *)bytes + filled, chunk, 0);
		if (count <= 0) break;
		filled += (size_t)count;
	}
	if (filled != length || !valid_logo_mesh(bytes, length)) {
		free(bytes);
		send_upload_error(client, 400, "Bad Request", "Invalid VJMESH1 data");
		return;
	}
	char *directory = obs_module_config_path("logos");
#ifndef NDEBUG
	/* Local debug builds can keep runtime fixtures inside a writable test
	 * workspace without changing the production plugin-config location. */
	const char *test_directory = getenv("VJLINK_TEST_LOGO_DIR");
	if (test_directory && *test_directory) {
		if (directory) bfree(directory);
		directory = bstrdup(test_directory);
	}
#endif
	if (!directory || (os_mkdirs(directory) != MKDIR_SUCCESS &&
	                   !os_file_exists(directory))) {
		free(bytes);
		if (directory) bfree(directory);
		send_upload_error(client, 500, "Internal Server Error", "Logo directory unavailable");
		return;
	}
	char path[512], temp_path[520];
	int used = snprintf(path, sizeof(path), "%s/logo-%llu.vjmesh",
	                    directory, (unsigned long long)os_gettime_ns());
	bfree(directory);
	if (used <= 0 || (size_t)used >= sizeof(path)) {
		free(bytes);
		send_upload_error(client, 500, "Internal Server Error", "Logo path too long");
		return;
	}
	snprintf(temp_path, sizeof(temp_path), "%s.tmp", path);
	FILE *file = fopen(temp_path, "wb");
	bool written = file && fwrite(bytes, 1, length, file) == length;
	if (file && fclose(file) != 0) written = false;
	free(bytes);
	if (!written || os_rename(temp_path, path) != 0) {
		remove(temp_path);
		send_upload_error(client, 500, "Internal Server Error", "Logo file could not be saved");
		return;
	}
	struct logo_apply_task task = { .path = path, .success = false };
	obs_queue_task(OBS_TASK_UI, apply_logo_to_source, &task, true);
	if (!task.success) {
		remove(path);
		send_upload_error(client, 409, "Conflict",
		                  "Add one active VJLink Compositor source in OBS");
		return;
	}
	obs_data_t *json = obs_data_create();
	obs_data_set_bool(json, "success", true);
	obs_data_set_string(json, "path", path);
	const char *response = obs_data_get_json(json);
	send_response(client, 200, "OK", "application/json",
	              response, strlen(response));
	obs_data_release(json);
}

/* Parse HTTP request and serve file */
static void handle_client(socket_t client)
{
	char buf[4096];
	/* A stalled local upload must not monopolize the single server thread. */
#ifdef _WIN32
	DWORD timeout_ms = 10000;
	setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
	           (const char *)&timeout_ms, sizeof(timeout_ms));
#else
	struct timeval timeout = {10, 0};
	setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
	           (const char *)&timeout, sizeof(timeout));
#endif
	int received = recv(client, buf, sizeof(buf) - 1, 0);
	if (received <= 0) return;
	buf[received] = '\0';
	if (strncmp(buf, "POST /api/logo-mesh HTTP/1.",
	            sizeof("POST /api/logo-mesh HTTP/1.") - 1) == 0) {
		handle_mesh_upload(client, buf, (size_t)received, sizeof(buf));
		return;
	}

	/* Parse method and path from first line: "GET /path HTTP/1.1" */
	if (strncmp(buf, "GET ", 4) != 0) {
		const char *body = "<h1>405 Method Not Allowed</h1>";
		send_response(client, 405, "Method Not Allowed", "text/html",
		              body, strlen(body));
		return;
	}

	char *path_start = buf + 4;
	char *path_end = strchr(path_start, ' ');
	if (!path_end) return;
	*path_end = '\0';

	/* Security: reject paths with ".." */
	if (strstr(path_start, "..")) {
		const char *body = "<h1>403 Forbidden</h1>";
		send_response(client, 403, "Forbidden", "text/html",
		              body, strlen(body));
		return;
	}

	/* Default: serve vjlink-control.html */
	const char *request_path = path_start;
	if (strcmp(request_path, "/") == 0)
		request_path = "/vjlink-control.html";

	/* Strip query string */
	char clean_path[256];
	strncpy(clean_path, request_path, sizeof(clean_path) - 1);
	clean_path[sizeof(clean_path) - 1] = '\0';
	char *query = strchr(clean_path, '?');
	if (query) *query = '\0';

	/* Percent-decode (%20 etc.) in place; files with spaces or non-ASCII
	 * names were never found. ".." is re-checked after decoding. */
	{
		char *r = clean_path, *w = clean_path;
		while (*r) {
			if (r[0] == '%' && isxdigit((unsigned char)r[1]) &&
			    isxdigit((unsigned char)r[2])) {
				char hex[3] = {r[1], r[2], 0};
				*w++ = (char)strtol(hex, NULL, 16);
				r += 3;
			} else {
				*w++ = *r++;
			}
		}
		*w = '\0';
	}
	if (strstr(clean_path, "..") || strchr(clean_path, '\\') ||
	    strchr(clean_path, ':')) {
		const char *body = "<h1>403 Forbidden</h1>";
		send_response(client, 403, "Forbidden", "text/html",
		              body, strlen(body));
		return;
	}

	/* Build full filesystem path.
	 * The HTTP root is the web-ui directory, but the Web UI also needs
	 * read-only access to sibling plugin-data folders for metadata-driven
	 * controls. Map these known folders to the parent data directory. */
	char filepath[1024];
	if (strncmp(clean_path, "/effects_meta/", 14) == 0 ||
	    strncmp(clean_path, "/effects/", 9) == 0 ||
	    strncmp(clean_path, "/presets/", 9) == 0 ||
	    strncmp(clean_path, "/textures/", 10) == 0) {
		char data_root[512];
		strncpy(data_root, g_webui_path, sizeof(data_root) - 1);
		data_root[sizeof(data_root) - 1] = '\0';

		char *last_sep = strrchr(data_root, '/');
#ifdef _WIN32
		char *last_bslash = strrchr(data_root, '\\');
		if (!last_sep || (last_bslash && last_bslash > last_sep))
			last_sep = last_bslash;
#endif
		if (last_sep)
			*last_sep = '\0';

		snprintf(filepath, sizeof(filepath), "%s%s", data_root,
		         clean_path);
	} else {
		snprintf(filepath, sizeof(filepath), "%s%s", g_webui_path,
		         clean_path);
	}

	/* Convert forward slashes to backslashes on Windows */
#ifdef _WIN32
	for (char *p = filepath; *p; p++) {
		if (*p == '/') *p = '\\';
	}
#endif

	serve_file(client, filepath);
}

/* Server thread */
static void *server_thread_func(void *arg)
{
	UNUSED_PARAMETER(arg);

	blog(LOG_INFO, "[VJLink] HTTP server running on port %u", g_port);

	while (g_running) {
		fd_set readfds;
		FD_ZERO(&readfds);
		FD_SET(g_listen_sock, &readfds);

		struct timeval tv;
		tv.tv_sec = 0;
		tv.tv_usec = 200000; /* 200ms timeout for clean shutdown */

		int ready = select((int)g_listen_sock + 1, &readfds, NULL,
		                   NULL, &tv);
		if (ready <= 0) continue;

		if (FD_ISSET(g_listen_sock, &readfds)) {
			struct sockaddr_in client_addr;
#ifdef _WIN32
			int addr_len = sizeof(client_addr);
#else
			socklen_t addr_len = sizeof(client_addr);
#endif
			socket_t client = accept(g_listen_sock,
				(struct sockaddr *)&client_addr, &addr_len);

			if (client != INVALID_SOCK) {
				/* Single-threaded server: a client that connects
				 * but never sends (browser preconnect sockets do
				 * exactly that) blocked recv() forever, hanging
				 * the Web UI and vjlink_http_server_stop() on OBS
				 * exit. Bound every client to 2 s. */
#ifdef _WIN32
				DWORD timeout_ms = 2000;
				setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
				           (const char *)&timeout_ms, sizeof(timeout_ms));
				setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
				           (const char *)&timeout_ms, sizeof(timeout_ms));
#else
				struct timeval timeout = {2, 0};
				setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
				           &timeout, sizeof(timeout));
				setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
				           &timeout, sizeof(timeout));
#endif
				handle_client(client);
				closesocket_fn(client);
			}
		}
	}

	blog(LOG_INFO, "[VJLink] HTTP server thread exiting");
	return NULL;
}

bool vjlink_http_server_start(uint16_t port, const char *webui_dir)
{
	if (g_running) return true;

	if (!webui_dir || !*webui_dir) {
		blog(LOG_ERROR, "[VJLink] No web-ui directory provided");
		return false;
	}

#ifdef _WIN32
	WSADATA wsa;
	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
		blog(LOG_ERROR, "[VJLink] WSAStartup failed");
		return false;
	}
#endif

	strncpy(g_webui_path, webui_dir, sizeof(g_webui_path) - 1);
	g_webui_path[sizeof(g_webui_path) - 1] = '\0';

	blog(LOG_INFO, "[VJLink] HTTP server serving from: %s", g_webui_path);

	/* Create listening socket */
	g_listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (g_listen_sock == INVALID_SOCK) {
		blog(LOG_ERROR, "[VJLink] Failed to create HTTP socket");
		return false;
	}

	/* Allow address reuse */
	int opt = 1;
	setsockopt(g_listen_sock, SOL_SOCKET, SO_REUSEADDR,
	           (const char *)&opt, sizeof(opt));

	/* Bind to port */
	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); /* localhost only */
	addr.sin_port = htons(port);

	if (bind(g_listen_sock, (struct sockaddr *)&addr,
	         sizeof(addr)) != 0) {
		blog(LOG_ERROR, "[VJLink] Failed to bind HTTP server to port %u "
		     "(port in use?)", port);
		closesocket_fn(g_listen_sock);
		g_listen_sock = INVALID_SOCK;
		return false;
	}

	if (listen(g_listen_sock, 5) != 0) {
		blog(LOG_ERROR, "[VJLink] Failed to listen on HTTP socket");
		closesocket_fn(g_listen_sock);
		g_listen_sock = INVALID_SOCK;
		return false;
	}

	g_port = port;
	g_running = true;

	/* Start server thread */
	if (pthread_create(&g_server_thread, NULL, server_thread_func,
	                   NULL) != 0) {
		blog(LOG_ERROR, "[VJLink] Failed to create HTTP server thread");
		g_running = false;
		closesocket_fn(g_listen_sock);
		g_listen_sock = INVALID_SOCK;
		return false;
	}

	blog(LOG_INFO,
	     "[VJLink] HTTP server started: http://localhost:%u", port);
	return true;
}

void vjlink_http_server_stop(void)
{
	if (!g_running) return;

	g_running = false;

	/* Close listening socket to unblock select() */
	if (g_listen_sock != INVALID_SOCK) {
		closesocket_fn(g_listen_sock);
		g_listen_sock = INVALID_SOCK;
	}

	/* Wait for thread to finish */
	pthread_join(g_server_thread, NULL);

#ifdef _WIN32
	WSACleanup();
#endif

	blog(LOG_INFO, "[VJLink] HTTP server stopped");
}

bool vjlink_http_server_is_running(void)
{
	return g_running;
}

uint16_t vjlink_http_server_get_port(void)
{
	return g_port;
}
