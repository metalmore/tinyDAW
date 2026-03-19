/*
 * daw.c - Minimale CLI-DAW ohne ncurses, nur ANSI Escape Codes
 *
 * Kompilieren:
 *   gcc -o cli_daw daw.c -lsndfile -lasound -lpthread -lm
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <termios.h>
#include <sndfile.h>
#include <alsa/asoundlib.h>
#include <pthread.h>


/* ANSI Escape Codes */
#define CLEAR       "\033[2J"
#define HOME        "\033[H"
#define HIDE_CURSOR "\033[?25l"
#define SHOW_CURSOR "\033[?25h"
#define RESET       "\033[0m"
#define BOLD        "\033[1m"
#define DIM         "\033[2m"
#define REVERSE     "\033[7m"

static void term_clear(void)
{
    write(STDOUT_FILENO, CLEAR HOME, sizeof(CLEAR HOME) - 1);
}

/* Raw mode */
static struct termios g_orig;

static void raw_on(void)
{
    tcgetattr(STDIN_FILENO, &g_orig);
    struct termios r = g_orig;
    r.c_lflag &= ~(ECHO | ICANON);
    r.c_cc[VMIN]  = 0;
    r.c_cc[VTIME] = 1;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &r);
    write(STDOUT_FILENO, HIDE_CURSOR, sizeof(HIDE_CURSOR) - 1);
}

static void raw_off(void)
{
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_orig);
    write(STDOUT_FILENO, SHOW_CURSOR, sizeof(SHOW_CURSOR) - 1);
}

#define MAX_TRACKS    32
#define BUF_FRAMES  1024

typedef struct {
    int        id;
    char       name[64];
    float     *samples;
    sf_count_t sample_count;
    int        channels;
    int        samplerate;
    int        has_audio;
    int        muted;
} Track;

typedef struct {
    Track  tracks[MAX_TRACKS];
    int    track_count;
    int    selected;
    int    playing;
    int    running;
} DAW;

/********************************/

#define M 16
const char playbar[M];


/********************************/

static DAW             g_daw;
static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;

static void init_track(Track *t, int id)
{
    memset(t, 0, sizeof(Track));
    t->id = id;
    snprintf(t->name, sizeof(t->name), "Track %d", id);
}

static int load_audio(Track *t, const char *path)
{
    SF_INFO info = {0};
    SNDFILE *sf  = sf_open(path, SFM_READ, &info);
    if (!sf) return -1;
    sf_count_t total = info.frames * info.channels;
    float *buf = malloc(total * sizeof(float));
    if (!buf) { sf_close(sf); return -1; }
    sf_read_float(sf, buf, total);
    sf_close(sf);
    if (t->samples) free(t->samples);
    t->samples      = buf;
    t->sample_count = total;
    t->channels     = info.channels;
    t->samplerate   = info.samplerate;
    t->has_audio    = 1;
    const char *base = strrchr(path, '/');
    snprintf(t->name, sizeof(t->name), "%s", base ? base + 1 : path);
    return 0;
}

static void free_track(Track *t)
{
    if (t->samples) { free(t->samples); t->samples = NULL; }
    t->has_audio = 0; t->sample_count = 0;
    snprintf(t->name, sizeof(t->name), "Track %d", t->id);
}

static void *playback_thread(void *arg)
{
    (void)arg;
    int rate = 44100, chans = 2;
    pthread_mutex_lock(&g_mtx);
    for (int i = 0; i < g_daw.track_count; i++)
        if (g_daw.tracks[i].has_audio)
            { rate = g_daw.tracks[i].samplerate; chans = g_daw.tracks[i].channels; break; }
    pthread_mutex_unlock(&g_mtx);

    snd_pcm_t *pcm;
    if (snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) < 0) goto done;
    snd_pcm_set_params(pcm, SND_PCM_FORMAT_FLOAT_LE,
        SND_PCM_ACCESS_RW_INTERLEAVED, chans, rate, 1, 50000);

    float mix[BUF_FRAMES * 8];
    sf_count_t pos = 0;

    while (g_daw.running && g_daw.playing) {
        memset(mix, 0, sizeof(mix));
        int any = 0;
        pthread_mutex_lock(&g_mtx);
        for (int t = 0; t < g_daw.track_count; t++) {
            Track *tr = &g_daw.tracks[t];
            if (!tr->has_audio || tr->muted || tr->channels != chans) continue;
            for (int f = 0; f < BUF_FRAMES; f++) {
                sf_count_t idx = (pos + f) * chans;
                if (idx + chans - 1 >= tr->sample_count) break;
                for (int c = 0; c < chans; c++) mix[f*chans+c] += tr->samples[idx+c];
                any = 1;
            }
        }
        pthread_mutex_unlock(&g_mtx);
        pos += BUF_FRAMES;
        for (int i = 0; i < BUF_FRAMES * chans; i++) {
            if (mix[i] > 1.0f) mix[i] = 1.0f;
            else if (mix[i] < -1.0f) mix[i] = -1.0f;
        }
        snd_pcm_writei(pcm, mix, BUF_FRAMES);
        if (!any) break;
    }
    snd_pcm_drain(pcm);
    snd_pcm_close(pcm);
done:
    g_daw.playing = 0;
    return NULL;
}

static void start_play(void)
{
    if (g_daw.playing) return;
    g_daw.playing = 1;
    pthread_t tid;
    pthread_create(&tid, NULL, playback_thread, NULL);
    pthread_detach(tid);
}

static void stop_play(void) { g_daw.playing = 0; }

static void draw(void)
{
    term_clear();
    printf(BOLD "[+] Hinzufügen  [-] Entfernen  [SPACE] Play/Stop  "
                "[j/k] Auswahl  [m] Mute  [q] Beenden\n\n" RESET);
    for (int i = 0; i < g_daw.track_count; i++) {
        Track *t = &g_daw.tracks[i];
        if (i == g_daw.selected) printf(REVERSE);
        if (t->has_audio) {
            double dur = (double)t->sample_count / t->channels / t->samplerate;
            printf(" %2d | %-28s | %5.1fs | %dch | %dHz%s",
                t->id, t->name, dur, t->channels, t->samplerate,
                t->muted ? " [MUTE]" : "");
            write(1, playbar, M);
        } else {
            printf(" %2d | %-28s | (leer)", t->id, t->name);
        }
        if (i == g_daw.selected) printf(RESET);
        printf("\n");
    }
    printf(DIM "\n%s | Spuren: %d\n" RESET,
        g_daw.playing ? "▶ PLAYING" : "■ STOPPED", g_daw.track_count);
    fflush(stdout);
}

static void splash(void)
{
    term_clear();
    printf(BOLD "\n\n        CLI-DAW\n        Command-Line Digital Audio Workstation\n\n" RESET
           DIM  "        Press ENTER to continue...\n" RESET);
    fflush(stdout);
    raw_off(); getchar(); raw_on();
}

static void remove_selected(void)
{
    DAW *d = &g_daw;
    if (!d->track_count) return;
    Track *t = &d->tracks[d->selected];
    if (t->has_audio) {
        raw_off();
        printf("\nSpur '%s' hat Audio. Wirklich loeschen? (j/n): ", t->name);
        fflush(stdout);
        int ch = getchar();
        raw_on();
        if (ch != 'j' && ch != 'J') return;
    }
    free_track(t);
    for (int i = d->selected; i < d->track_count - 1; i++) {
        d->tracks[i] = d->tracks[i + 1];
        d->tracks[i].id = i + 1;
    }
    d->track_count--;
    if (d->selected >= d->track_count && d->selected > 0) d->selected--;
}

int main(int argc, char *argv[])
{
    memset(&g_daw, 0, sizeof(g_daw));
    g_daw.running = 1;

    for (int i = 1; i < argc && g_daw.track_count < MAX_TRACKS; i++) {
        Track *t = &g_daw.tracks[g_daw.track_count];
        init_track(t, g_daw.track_count + 1);
        if (load_audio(t, argv[i]) == 0) g_daw.track_count++;
        else fprintf(stderr, "Warnung: '%s' nicht ladbar\n", argv[i]);
    }
    if (!g_daw.track_count) { init_track(&g_daw.tracks[0], 1); g_daw.track_count = 1; }

    raw_on();
    splash();

    while (g_daw.running) {
        draw();
        char ch = 0;
        read(STDIN_FILENO, &ch, 1);
        switch (ch) {
        case 'q': case 'Q': g_daw.running = 0; break;
        case '+': case '=':
            if (g_daw.track_count < MAX_TRACKS) {
                init_track(&g_daw.tracks[g_daw.track_count], g_daw.track_count + 1);
                g_daw.selected = g_daw.track_count++;
            }
            break;
        case '-': stop_play(); remove_selected(); break;
        case 'k': if (g_daw.selected > 0) g_daw.selected--; break;
        case 'j': if (g_daw.selected < g_daw.track_count - 1) g_daw.selected++; break;
        case 'm': case 'M': g_daw.tracks[g_daw.selected].muted ^= 1; break;
        case ' ': g_daw.playing ? stop_play() : start_play(); break;
        }
    }

    stop_play();
    usleep(100000);
    raw_off();
    term_clear();
    for (int i = 0; i < g_daw.track_count; i++)
        if (g_daw.tracks[i].samples) free(g_daw.tracks[i].samples);
    return 0;
}