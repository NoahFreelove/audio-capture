#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <signal.h>
#include <time.h>
#include <errno.h>
#include <unistd.h>
#include <getopt.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <termios.h>

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

enum mode { MODE_ROLLING, MODE_CONTINUOUS };

struct ring {
	float *data;
	size_t capacity_frames;
	size_t channels;
	size_t write_pos;
	bool wrapped;
};

struct ctx {
	struct pw_main_loop *loop;
	struct pw_stream *stream;

	enum mode mode;
	const char *target;
	const char *out_path;
	const char *out_dir;
	double rolling_seconds;

	uint32_t rate;
	uint32_t channels;
	bool format_ready;

	struct ring ring;
	FILE *out_fp;
	uint64_t frames_written;
};

static int wav_write_header(FILE *fp, uint32_t rate, uint16_t channels,
                            uint32_t data_bytes) {
	uint16_t bits = 32;
	uint16_t fmt_code = 3; /* IEEE float */
	uint16_t block = channels * (bits / 8);
	uint32_t byte_rate = rate * block;
	uint32_t riff_size = 36 + data_bytes;
	uint32_t fmt_size = 16;

	if (fseek(fp, 0, SEEK_SET) != 0) return -1;
	if (fwrite("RIFF", 1, 4, fp) != 4) return -1;
	if (fwrite(&riff_size, 4, 1, fp) != 1) return -1;
	if (fwrite("WAVEfmt ", 1, 8, fp) != 8) return -1;
	if (fwrite(&fmt_size, 4, 1, fp) != 1) return -1;
	if (fwrite(&fmt_code, 2, 1, fp) != 1) return -1;
	if (fwrite(&channels, 2, 1, fp) != 1) return -1;
	if (fwrite(&rate, 4, 1, fp) != 1) return -1;
	if (fwrite(&byte_rate, 4, 1, fp) != 1) return -1;
	if (fwrite(&block, 2, 1, fp) != 1) return -1;
	if (fwrite(&bits, 2, 1, fp) != 1) return -1;
	if (fwrite("data", 1, 4, fp) != 4) return -1;
	if (fwrite(&data_bytes, 4, 1, fp) != 1) return -1;
	return 0;
}

static int dump_ring_to_wav(const struct ring *r, uint32_t rate, const char *path) {
	FILE *fp = fopen(path, "wb");
	if (!fp) { perror(path); return -1; }

	size_t frames = r->wrapped ? r->capacity_frames : r->write_pos;
	uint32_t data_bytes = (uint32_t)(frames * r->channels * sizeof(float));

	if (wav_write_header(fp, rate, (uint16_t)r->channels, data_bytes) != 0) {
		fclose(fp); return -1;
	}

	/* Reorder so output is chronological: oldest first.
	 * RT thread may still be writing during this copy; tearing at the seam
	 * is acceptable for a demo (it's a few ms at the edge of the buffer). */
	if (r->wrapped) {
		size_t tail = r->capacity_frames - r->write_pos;
		fwrite(&r->data[r->write_pos * r->channels],
		       sizeof(float) * r->channels, tail, fp);
		fwrite(&r->data[0],
		       sizeof(float) * r->channels, r->write_pos, fp);
	} else {
		fwrite(&r->data[0],
		       sizeof(float) * r->channels, r->write_pos, fp);
	}
	fclose(fp);
	return 0;
}

static void on_param_changed(void *userdata, uint32_t id, const struct spa_pod *param) {
	struct ctx *c = userdata;
	if (param == NULL || id != SPA_PARAM_Format) return;
	if (c->format_ready) return;

	struct spa_audio_info info = { 0 };
	if (spa_format_parse(param, &info.media_type, &info.media_subtype) < 0) return;
	if (info.media_type != SPA_MEDIA_TYPE_audio ||
	    info.media_subtype != SPA_MEDIA_SUBTYPE_raw) return;
	if (spa_format_audio_raw_parse(param, &info.info.raw) < 0) return;

	c->rate = info.info.raw.rate;
	c->channels = info.info.raw.channels;
	c->format_ready = true;

	fprintf(stderr, "[capture] negotiated: %u Hz, %u ch, f32\n",
	        c->rate, c->channels);

	if (c->mode == MODE_ROLLING) {
		size_t cap = (size_t)(c->rolling_seconds * c->rate);
		size_t bytes = cap * c->channels * sizeof(float);
		c->ring.data = calloc(cap * c->channels, sizeof(float));
		if (!c->ring.data) {
			fprintf(stderr, "[capture] OOM allocating %.1f MB\n", bytes / 1e6);
			pw_main_loop_quit(c->loop);
			return;
		}
		c->ring.capacity_frames = cap;
		c->ring.channels = c->channels;
		fprintf(stderr, "[capture] rolling buffer: %.1fs (%.1f MB)\n",
		        c->rolling_seconds, bytes / 1e6);
	} else {
		c->out_fp = fopen(c->out_path, "wb");
		if (!c->out_fp) { perror(c->out_path); pw_main_loop_quit(c->loop); return; }
		wav_write_header(c->out_fp, c->rate, (uint16_t)c->channels, 0);
		fprintf(stderr, "[capture] writing to %s\n", c->out_path);
	}
}

static void on_process(void *userdata) {
	struct ctx *c = userdata;
	struct pw_buffer *b;
	if (!(b = pw_stream_dequeue_buffer(c->stream))) return;

	struct spa_buffer *buf = b->buffer;
	uint8_t *raw = buf->datas[0].data;
	if (!raw) { pw_stream_queue_buffer(c->stream, b); return; }

	uint32_t offset = buf->datas[0].chunk->offset;
	uint32_t bytes  = buf->datas[0].chunk->size;
	const float *src = (const float *)(raw + offset);
	uint32_t frames  = bytes / (c->channels * sizeof(float));

	if (c->mode == MODE_ROLLING) {
		struct ring *r = &c->ring;
		if (r->data) {
			uint32_t remaining = frames;
			const float *p = src;
			while (remaining > 0) {
				size_t tail = r->capacity_frames - r->write_pos;
				size_t take = remaining < tail ? remaining : tail;
				memcpy(&r->data[r->write_pos * r->channels], p,
				       take * r->channels * sizeof(float));
				r->write_pos += take;
				if (r->write_pos >= r->capacity_frames) {
					r->write_pos = 0;
					r->wrapped = true;
				}
				p += take * r->channels;
				remaining -= (uint32_t)take;
			}
		}
	} else if (c->out_fp) {
		fwrite(src, sizeof(float) * c->channels, frames, c->out_fp);
		c->frames_written += frames;
	}

	pw_stream_queue_buffer(c->stream, b);
}

static const struct pw_stream_events stream_events = {
	PW_VERSION_STREAM_EVENTS,
	.param_changed = on_param_changed,
	.process = on_process,
};

static void do_dump(struct ctx *c) {
	if (c->mode != MODE_ROLLING) {
		fprintf(stderr, "\r[capture] nothing to clip (continuous mode)\n");
		return;
	}
	if (!c->format_ready || !c->ring.data) {
		fprintf(stderr, "\r[capture] no buffer yet\n");
		return;
	}
	time_t t = time(NULL);
	struct tm tm; localtime_r(&t, &tm);
	char name[64], path[512];
	strftime(name, sizeof(name), "capture-%Y%m%d-%H%M%S.wav", &tm);
	snprintf(path, sizeof(path), "%s/%s", c->out_dir, name);
	if (dump_ring_to_wav(&c->ring, c->rate, path) == 0)
		fprintf(stderr, "\r[capture] dumped %s\n", path);
	else
		fprintf(stderr, "\r[capture] dump failed\n");
}

static void on_sigusr1(void *userdata, int sig) {
	(void)sig;
	do_dump((struct ctx *)userdata);
}

static void on_quit(void *userdata, int sig) {
	(void)sig;
	struct ctx *c = userdata;
	pw_main_loop_quit(c->loop);
}

/* ---- TTY raw-mode key handling ------------------------------------------ */

static struct termios g_orig_termios;
static bool g_tty_modified = false;

static void restore_tty(void) {
	if (g_tty_modified) {
		tcsetattr(STDIN_FILENO, TCSANOW, &g_orig_termios);
		g_tty_modified = false;
	}
}

/* Disable ISIG so Ctrl-C/Ctrl-D arrive as bytes instead of signals/EOF;
 * disable ICANON so reads return per-keystroke; disable ECHO so the control
 * chars don't litter the terminal. Restored on exit. */
static int setup_tty_raw(void) {
	if (!isatty(STDIN_FILENO)) return -1;
	if (tcgetattr(STDIN_FILENO, &g_orig_termios) < 0) return -1;
	struct termios t = g_orig_termios;
	t.c_lflag &= ~(ISIG | ICANON | ECHO);
	t.c_cc[VMIN] = 1;
	t.c_cc[VTIME] = 0;
	if (tcsetattr(STDIN_FILENO, TCSANOW, &t) < 0) return -1;
	g_tty_modified = true;
	atexit(restore_tty);
	return 0;
}

static void on_stdin(void *userdata, int fd, uint32_t mask) {
	(void)mask;
	struct ctx *c = userdata;
	unsigned char buf[64];
	ssize_t n = read(fd, buf, sizeof(buf));
	if (n <= 0) { pw_main_loop_quit(c->loop); return; }
	for (ssize_t i = 0; i < n; i++) {
		if (buf[i] == 0x03) {        /* Ctrl-C */
			if (c->mode == MODE_ROLLING) do_dump(c);
			else pw_main_loop_quit(c->loop);
		} else if (buf[i] == 0x04) { /* Ctrl-D */
			pw_main_loop_quit(c->loop);
			return;
		}
	}
}

/* ---- config + setup TUI -------------------------------------------------- */

/* Persistent backing for c->target / c->out_dir when sourced from config or
 * the setup TUI (both outlive their producing function). */
static char g_source[256];
static char g_out_dir[512];

static void config_path(char *buf, size_t n) {
	const char *home = getenv("HOME"); if (!home) home = ".";
	snprintf(buf, n, "%s/.config/audio-capture/config", home);
}

static void load_config(struct ctx *c) {
	char path[768]; config_path(path, sizeof(path));
	FILE *fp = fopen(path, "r");
	if (!fp) return;
	char line[1024];
	while (fgets(line, sizeof(line), fp)) {
		char *nl = strchr(line, '\n'); if (nl) *nl = 0;
		if (line[0] == 0 || line[0] == '#') continue;
		char *eq = strchr(line, '='); if (!eq) continue;
		*eq = 0;
		const char *k = line, *v = eq + 1;
		if (strcmp(k, "source") == 0) {
			snprintf(g_source, sizeof(g_source), "%s", v);
			c->target = g_source;
		} else if (strcmp(k, "rolling_seconds") == 0) {
			c->rolling_seconds = atof(v);
		} else if (strcmp(k, "out_dir") == 0) {
			snprintf(g_out_dir, sizeof(g_out_dir), "%s", v);
			c->out_dir = g_out_dir;
		}
	}
	fclose(fp);
}

static int save_config(const char *source, double secs, const char *out_dir) {
	const char *home = getenv("HOME"); if (!home) home = ".";
	char dir[640]; snprintf(dir, sizeof(dir), "%s/.config", home);
	mkdir(dir, 0755);
	snprintf(dir, sizeof(dir), "%s/.config/audio-capture", home);
	mkdir(dir, 0755);
	char path[768]; config_path(path, sizeof(path));
	FILE *fp = fopen(path, "w");
	if (!fp) { perror(path); return -1; }
	fprintf(fp, "source=%s\n", source);
	fprintf(fp, "rolling_seconds=%g\n", secs);
	fprintf(fp, "out_dir=%s\n", out_dir);
	fclose(fp);
	fprintf(stderr, "[setup] saved %s\n", path);
	return 0;
}

struct dev { char name[256]; char fmt[64]; };

static int read_pactl_short(const char *cmd, struct dev *out, int max) {
	FILE *fp = popen(cmd, "r"); if (!fp) return 0;
	char line[1024]; int n = 0;
	while (fgets(line, sizeof(line), fp) && n < max) {
		char *nl = strchr(line, '\n'); if (nl) *nl = 0;
		char *fields[5] = {0}; char *p = line;
		for (int i = 0; i < 5 && p; i++) {
			fields[i] = p;
			p = strchr(p, '\t'); if (p) *p++ = 0;
		}
		if (!fields[1]) continue;
		snprintf(out[n].name, sizeof(out[n].name), "%s", fields[1]);
		snprintf(out[n].fmt,  sizeof(out[n].fmt),  "%s", fields[3] ? fields[3] : "");
		n++;
	}
	pclose(fp);
	return n;
}

static void read_default_sink(char *buf, size_t n) {
	buf[0] = 0;
	FILE *fp = popen("pactl info", "r"); if (!fp) return;
	char line[1024];
	while (fgets(line, sizeof(line), fp)) {
		if (strncmp(line, "Default Sink:", 13) == 0) {
			const char *p = line + 13;
			while (*p == ' ' || *p == '\t') p++;
			snprintf(buf, n, "%.255s", p);
			char *nl = strchr(buf, '\n'); if (nl) *nl = 0;
			break;
		}
	}
	pclose(fp);
}

/* Read a line; on empty input return default_val. */
static void prompt(const char *q, const char *default_val, char *buf, size_t n) {
	if (default_val) printf("%s [\033[36m%s\033[0m]: ", q, default_val);
	else             printf("%s: ", q);
	fflush(stdout);
	if (!fgets(buf, n, stdin)) { buf[0] = 0; }
	char *nl = strchr(buf, '\n'); if (nl) *nl = 0;
	if (buf[0] == 0 && default_val) snprintf(buf, n, "%s", default_val);
}

/* Returns 0 to continue into capture, -1 to exit. */
static int run_setup(struct ctx *c) {
	struct dev sinks[32], srcs[32];
	int ns = read_pactl_short("pactl list short sinks 2>/dev/null", sinks, 32);
	int nr = read_pactl_short("pactl list short sources 2>/dev/null", srcs, 32);

	char def_sink[256]; read_default_sink(def_sink, sizeof(def_sink));

	struct dev inputs[32]; int ni = 0;
	for (int i = 0; i < nr; i++) {
		size_t len = strlen(srcs[i].name);
		if (len > 8 && strcmp(srcs[i].name + len - 8, ".monitor") == 0) continue;
		inputs[ni++] = srcs[i];
	}

	printf("\n\033[1m── audio-capture setup ──\033[0m\n\n");
	printf("\033[1mOutputs\033[0m (tap what's playing — pre-DAC digital stream)\n");
	int idx = 1, sink_start = idx;
	int default_idx = 0;
	for (int i = 0; i < ns; i++, idx++) {
		bool is_def = (def_sink[0] && strcmp(sinks[i].name, def_sink) == 0);
		if (is_def) default_idx = idx;
		printf("  [%2d] %s  \033[2m%s\033[0m%s\n",
		       idx, sinks[i].name, sinks[i].fmt,
		       is_def ? "  \033[32m(default)\033[0m" : "");
	}
	if (ni > 0) {
		printf("\n\033[1mInputs\033[0m (mics and real capture devices)\n");
	}
	int input_start = idx;
	for (int i = 0; i < ni; i++, idx++) {
		printf("  [%2d] %s  \033[2m%s\033[0m\n",
		       idx, inputs[i].name, inputs[i].fmt);
	}
	int max_idx = idx - 1;
	if (max_idx < 1) {
		fprintf(stderr, "no devices found (is pactl installed?)\n");
		return -1;
	}
	printf("\n");

	char buf[512];
	int pick = 0;
	char defstr[16] = {0};
	if (default_idx) snprintf(defstr, sizeof(defstr), "%d", default_idx);
	while (pick < 1 || pick > max_idx) {
		prompt("Pick a device by number", defstr[0] ? defstr : NULL, buf, sizeof(buf));
		pick = atoi(buf);
	}

	char target[256];
	if (pick < input_start) {
		snprintf(target, sizeof(target), "%s.monitor", sinks[pick - sink_start].name);
	} else {
		snprintf(target, sizeof(target), "%s", inputs[pick - input_start].name);
	}
	printf("  \033[32m→\033[0m %s\n\n", target);

	char secs_def[32]; snprintf(secs_def, sizeof(secs_def), "%g",
	                            c->rolling_seconds > 0 ? c->rolling_seconds : 30.0);
	prompt("Clip duration (seconds, rolling buffer)", secs_def, buf, sizeof(buf));
	double secs = atof(buf);
	if (secs <= 0) secs = 30;

	const char *home = getenv("HOME"); if (!home) home = ".";
	char home_dl[512]; snprintf(home_dl, sizeof(home_dl), "%s/Downloads", home);
	char out_dir[512];
	prompt("Export directory", c->out_dir ? c->out_dir : home_dl, out_dir, sizeof(out_dir));

	printf("\n\033[1mSummary\033[0m\n");
	printf("  source:   %s\n", target);
	printf("  duration: %g s\n", secs);
	printf("  out dir:  %s\n\n", out_dir);

	prompt("Save as default config? [y/N]", "n", buf, sizeof(buf));
	if (buf[0] == 'y' || buf[0] == 'Y') save_config(target, secs, out_dir);

	prompt("Launch capture now? [Y/n]", "y", buf, sizeof(buf));
	if (buf[0] == 'n' || buf[0] == 'N') return -1;

	snprintf(g_source,  sizeof(g_source),  "%s", target);
	snprintf(g_out_dir, sizeof(g_out_dir), "%s", out_dir);
	c->target = g_source;
	c->out_dir = g_out_dir;
	c->rolling_seconds = secs;
	c->mode = MODE_ROLLING;
	return 0;
}

static void usage(const char *p) {
	fprintf(stderr,
	    "usage: %s [options]\n"
	    "  -r, --rolling SECONDS     keep last N seconds in RAM (default mode, 30s)\n"
	    "  -c, --continuous PATH     write straight to PATH.wav until SIGINT\n"
	    "  -s, --source NODE_NAME    capture from this node (default: system default)\n"
	    "  -o, --out-dir DIR         output directory (default: ~/Downloads)\n"
	    "      --setup               interactive TUI: pick device, set duration / out dir\n"
	    "  -l, --list                list sources and exit\n"
	    "  -h, --help                this\n"
	    "\n"
	    "config (loaded as defaults if present): ~/.config/audio-capture/config\n"
	    "\n"
	    "quick start:\n"
	    "  %s --setup            # pick a device, save defaults\n"
	    "  %s                    # run with saved config (Ctrl-C clip, Ctrl-D quit)\n"
	    "\n"
	    "or pick a device manually:\n"
	    "  %s --list             # show available sources\n"
	    "  %s --rolling 30 --source <NODE_NAME>\n"
	    "\n"
	    "backgrounded (no TTY): kill -USR1 <pid> to clip, kill -INT <pid> to quit\n",
	    p, p, p, p, p);
}

int main(int argc, char **argv) {
	struct ctx c = {0};
	c.mode = MODE_ROLLING;
	c.rolling_seconds = 30.0;

	load_config(&c);

	bool do_setup = false;
	static struct option opts[] = {
		{"rolling",    required_argument, 0, 'r'},
		{"continuous", required_argument, 0, 'c'},
		{"source",     required_argument, 0, 's'},
		{"out-dir",    required_argument, 0, 'o'},
		{"setup",      no_argument,       0,  1 },
		{"list",       no_argument,       0, 'l'},
		{"help",       no_argument,       0, 'h'},
		{0,0,0,0}
	};
	int ch;
	while ((ch = getopt_long(argc, argv, "r:c:s:o:lh", opts, NULL)) != -1) {
		switch (ch) {
		case 'r': c.mode = MODE_ROLLING; c.rolling_seconds = atof(optarg); break;
		case 'c': c.mode = MODE_CONTINUOUS; c.out_path = optarg; break;
		case 's': c.target = optarg; break;
		case 'o': c.out_dir = optarg; break;
		case  1 : do_setup = true; break;
		case 'l': return system("pactl list short sources");
		case 'h': usage(argv[0]); return 0;
		default:  usage(argv[0]); return 2;
		}
	}
	if (do_setup) {
		if (run_setup(&c) < 0) return 0;
	}
	if (c.mode == MODE_ROLLING && c.rolling_seconds <= 0) {
		fprintf(stderr, "rolling seconds must be > 0\n"); return 2;
	}

	char default_out_dir[512];
	if (!c.out_dir) {
		const char *home = getenv("HOME");
		if (!home) home = ".";
		snprintf(default_out_dir, sizeof(default_out_dir), "%s/Downloads", home);
		c.out_dir = default_out_dir;
	}

	/* Resolve a bare continuous-mode filename under out_dir; absolute paths
	 * and paths with a slash are honored as-is. */
	char resolved_continuous[768];
	if (c.mode == MODE_CONTINUOUS && c.out_path && !strchr(c.out_path, '/')) {
		snprintf(resolved_continuous, sizeof(resolved_continuous),
		         "%s/%s", c.out_dir, c.out_path);
		c.out_path = resolved_continuous;
	}

	pw_init(&argc, &argv);
	c.loop = pw_main_loop_new(NULL);
	if (!c.loop) { fprintf(stderr, "pw_main_loop_new failed\n"); return 1; }

	pw_loop_add_signal(pw_main_loop_get_loop(c.loop), SIGUSR1, on_sigusr1, &c);
	pw_loop_add_signal(pw_main_loop_get_loop(c.loop), SIGINT,  on_quit,    &c);
	pw_loop_add_signal(pw_main_loop_get_loop(c.loop), SIGTERM, on_quit,    &c);

	struct pw_properties *props = pw_properties_new(
		PW_KEY_MEDIA_TYPE,          "Audio",
		PW_KEY_MEDIA_CATEGORY,      "Capture",
		PW_KEY_MEDIA_ROLE,          "Music",
		PW_KEY_NODE_NAME,           "audio-capture",
		PW_KEY_STREAM_CAPTURE_SINK, "true",
		NULL);
	if (c.target)
		pw_properties_set(props, PW_KEY_TARGET_OBJECT, c.target);

	c.stream = pw_stream_new_simple(
		pw_main_loop_get_loop(c.loop),
		"audio-capture", props, &stream_events, &c);

	uint8_t pod_buf[1024];
	struct spa_pod_builder pb = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
	const struct spa_pod *params[1];
	params[0] = spa_format_audio_raw_build(&pb, SPA_PARAM_EnumFormat,
		&SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_F32));

	if (pw_stream_connect(c.stream,
			PW_DIRECTION_INPUT, PW_ID_ANY,
			PW_STREAM_FLAG_AUTOCONNECT |
			PW_STREAM_FLAG_MAP_BUFFERS |
			PW_STREAM_FLAG_RT_PROCESS,
			params, 1) < 0) {
		fprintf(stderr, "pw_stream_connect failed\n");
		return 1;
	}

	fprintf(stderr, "[capture] mode=%s target=%s pid=%d\n",
	        c.mode == MODE_ROLLING ? "rolling" : "continuous",
	        c.target ? c.target : "(default)", (int)getpid());

	bool tty = (setup_tty_raw() == 0);
	if (tty) {
		pw_loop_add_io(pw_main_loop_get_loop(c.loop), STDIN_FILENO,
		               SPA_IO_IN, false, on_stdin, &c);
		fprintf(stderr, "[capture] %s, Ctrl-D to quit  (kill -USR1 %d / kill -INT %d also work)\n",
		        c.mode == MODE_ROLLING ? "Ctrl-C to clip" : "Ctrl-C to quit",
		        (int)getpid(), (int)getpid());
	} else {
		fprintf(stderr, "[capture] no TTY: kill -USR1 %d to clip, kill -INT %d to quit\n",
		        (int)getpid(), (int)getpid());
	}

	pw_main_loop_run(c.loop);

	pw_stream_destroy(c.stream);
	pw_main_loop_destroy(c.loop);
	pw_deinit();

	if (c.mode == MODE_CONTINUOUS && c.out_fp) {
		uint32_t data_bytes =
			(uint32_t)(c.frames_written * c.channels * sizeof(float));
		wav_write_header(c.out_fp, c.rate, (uint16_t)c.channels, data_bytes);
		fclose(c.out_fp);
		fprintf(stderr, "[capture] wrote %llu frames (%.2fs) to %s\n",
		        (unsigned long long)c.frames_written,
		        (double)c.frames_written / c.rate, c.out_path);
	}
	if (c.mode == MODE_ROLLING) free(c.ring.data);
	return 0;
}
