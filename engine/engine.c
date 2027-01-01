/*
 * memrium_web_engine: WPE WebKit pages (tabs) without a window. The browser (memrium_web) runs it, sends it what the user
 * does as lines on its standard input, and reads on its standard output what happened. The page's picture goes into a
 * file in the runtime directory (premultiplied BGRA, no padding), one of two slots at a time:
 *
 * Pages are numbered; the browser numbers the ones it opens from 1, the engine those a page opens from 1000000.
 * What is done (loading, input) goes to the page shown.
 *
 *   in:   open ID | show ID | close ID
 *         load URL | back | forward | reload | stop | size W H SCALE | ack
 *         move X Y MODS | button DOWN X Y BUTTON MODS | scroll X Y DX DY PRECISE MODS | key DOWN CODE KEYVAL MODS
 *         clip TEXT (what the system's clipboard holds, told before a paste)
 *         palette GROUND(r g b) INK(r g b) ACCENT(r g b) (the theme's, for pages painted with it) | accent R G B (the desktop's accent, 0..255: the colour of selected text)
 *         marks ROUND MOVE (0/1: selected text drawn rounded, and its shape moving)
 *         release N (a buffer is the engine's again) | share 1 FORMAT:MODIFIER … | share 0 (see buffers.h)
 *         paint 0|1 (every page is painted with the palette, but those with d or o)
 *         sites HOST|FLAGS|AGENT|LAT|LON|ZONE … (what is turned on per site; FLAGS: c copy, p paste, a awake, h not held,
 *         d dark, t the theme's colours, o keeps its own colours whatever `paint` says, f full screen stays in the tab, s screen size hidden; AGENT: - chrome android iphone; LAT LON ZONE: - for one's own place) | video WHAT | unclutter
 *         pip ID W H (the video of page ID fills a picture of this size, sent apart from the pages') | pip 0 | pipack
 *         pipdo toggle|back|forward | lang TAG… (what sites are asked for, the first most)
 *         pagetext (the page in front says its text) | mark JSON (colours and words painted on the page) | unmark
 *         apply FEATURE (copy paste awake nohold dark theme hidescreen: turned on for the page in front, at once) | hardreload | zoom FACTOR | find TEXT | findnext | findprev | findend | edit COMMAND | unfullscreen
 *   out:  frame ID SLOT W H | title ID TEXT | uri ID URL | progress ID 0..1 | loading ID 0|1 | history ID BACK FORWARD
 *         pointer ID link|text|default | status ID URL | opened ID BACKGROUND | closed ID
 *         icon ID W H HEX (the site's icon, premultiplied BGRA) | copy ID TEXT (a page put text on the clipboard)
 *
 *         link ID URL, image ID URL, then menu ID FLAGS (1 a text field, 2 text is selected): a context menu is wanted
 *         pagetext ID TEXT (escaped) | aimarked ID COUNT | found ID COUNT | fullscreen ID 0|1 | pipframe ID W H (in FRAMES_FILE.pip) | pipplays ID 0|1 [W H of the video] | pipend ID
 *         dialogdefault N TEXT, then dialog ID N alert|confirm|prompt|leave TEXT: the page's script waits for `answer`
 *         ask ID N KINDS (camera microphone screen location notifications, with commas): wanted, `grant N 0|1` answers
 *         unask ID (the page left: its questions are gone) | notify ID TITLE\tBODY (escaped)
 *         choose ID MULTIPLE TYPES (MIME types, with commas): files are wanted for the page, `chosen` gives them
 *         download N PATH | downloading N 0..1 BYTES | downloaded N | downloadfail N WHY (files go to the downloads
 *         folder, or MEMRIUM_WEB_DOWNLOADS)
 *
 *         ruleset 0 LIST | rulesetfail 0 LIST WHY
 *
 *   in:   rules LIST STAMP FILE (WebKit content rules, compiled once for a stamp) | block 0|1 | excepts HOST…
 *         answer N 0|1 TEXT | chosen [TAB PATH]… (nothing: none) | cancel N
 *
 * In TEXT of `clip` and `copy` a backslash, a line feed and a carriage return are written \\, \n and \r.
 *
 * Coordinates are logical px; MODS is a bit set: 1 ctrl, 2 shift, 4 alt, 8 super. A frame is not overwritten until it
 * was answered with `ack`; frames made meanwhile wait, only the newest.
 *
 *   memrium_web_engine FRAMES_FILE DATA_DIR CACHE_DIR
 */
#include <fcntl.h>
#include <glib-unix.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <signal.h>
#include <unistd.h>
#include <wpe/headless/wpe-headless.h>
#include <wpe/webkit.h>
/* selection_js and quotes_js, made from the .js files by engine.nix */
#include "selection.h"
#include "quotes.h"
#include "sites.h"
#include "passwords.h"

#include "buffers.h"
static int last_handed;
static void note_handed(int number)
{
    last_handed = number;
}

#define SLOT_BYTES (40u * 1024 * 1024)

typedef struct {
    int id;
    WebKitWebView *web;
    WPEView *view;
    /* a document of its own has arrived (a page opened only to fetch a file never has one) */
    int committed;
    /* what the browser adds to this page, and whether the rules against ads are among it */
    WebKitUserContentManager *content;
    int blocking;
    /* its process died: how often lately (since when), and whether the page saying so stands in its place
     * (1: it is on its way, 2: it is there) */
    int crashes, down;
    gint64 crashed_since;
} Page;

static GHashTable *pages;
static Page *shown;
static WPEDisplay *display;
static WebKitNetworkSession *session;
/* what the engine adds to every page */
static WebKitUserScript *selection;
static WebKitUserScript *passwords;
static WebKitUserStyleSheet *sheet;
/* the rules against ads and trackers: LIST -> WebKitUserContentFilter, whether to use them, and where not to */
static WebKitUserContentFilterStore *store;
static GHashTable *rules;
static int block_on = 1;
static char **excepts;
static int next_id = 1000000;
static int width = 800, height = 600;
static double scale = 1;
static GMainLoop *loop;
static int frames_fd;
static int slot;
static int in_flight;
/* the newest picture: what was sent last, or what waits for the `ack` (`waiting`) */
static guint8 *kept;
static size_t kept_room;
static int kept_id, kept_w, kept_h;
static int waiting;

static void say(const char *what, int id, const char *text)
{
    char *clean = g_strdup(text ? text : "");
    for (char *p = clean; *p; p++)
        if (*p == '\n' || *p == '\r')
            *p = ' ';
    printf("%s %d %s\n", what, id, clean);
    fflush(stdout);
    g_free(clean);
}

/* ads and trackers: whether a page's site is to be blocked on */
static int allowed(Page *page)
{
    if (!block_on)
        return 0;
    const char *uri = page->web ? webkit_web_view_get_uri(page->web) : NULL;
    GUri *parsed = uri ? g_uri_parse(uri, G_URI_FLAGS_NONE, NULL) : NULL;
    const char *host = parsed ? g_uri_get_host(parsed) : NULL;
    int yes = 1;
    for (char **e = excepts; host && e && *e; e++) {
        size_t h = strlen(host), n = strlen(*e);
        if (n && h >= n && !g_ascii_strcasecmp(host + h - n, *e) && (h == n || host[h - n - 1] == '.'))
            yes = 0;
    }
    if (parsed)
        g_uri_unref(parsed);
    return yes;
}

static void refill(Page *page)
{
    page->blocking = allowed(page);
    webkit_user_content_manager_remove_all_filters(page->content);
    if (!page->blocking)
        return;
    GHashTableIter each;
    gpointer filter;
    g_hash_table_iter_init(&each, rules);
    while (g_hash_table_iter_next(&each, NULL, &filter))
        webkit_user_content_manager_add_filter(page->content, filter);
}

static void refill_all(void)
{
    GHashTableIter each;
    gpointer page;
    g_hash_table_iter_init(&each, pages);
    while (g_hash_table_iter_next(&each, NULL, &page))
        refill(page);
}

/* one list's rules being taken: its name, what they are kept as, the file they are made from */
typedef struct {
    char *list, *kept, *file;
} Taking;

static void use_rules(Taking *t, WebKitUserContentFilter *filter)
{
    g_hash_table_replace(rules, g_strdup(t->list), filter);
    refill_all();
    say("ruleset", 0, t->list);
}

static void taking_done(Taking *t)
{
    g_free(t->list);
    g_free(t->kept);
    g_free(t->file);
    g_free(t);
}

/* what was compiled from a list's older texts goes */
static void listed(GObject *source, GAsyncResult *result, gpointer data)
{
    Taking *t = data;
    char **all = webkit_user_content_filter_store_fetch_identifiers_finish(store, result);
    char *start = g_strconcat(t->list, "-", NULL);
    for (char **one = all; one && *one; one++)
        if (g_str_has_prefix(*one, start) && strcmp(*one, t->kept))
            webkit_user_content_filter_store_remove(store, *one, NULL, NULL, NULL);
    g_free(start);
    g_strfreev(all);
    taking_done(t);
}

static void compiled_now(GObject *source, GAsyncResult *result, gpointer data)
{
    Taking *t = data;
    GError *error = NULL;
    WebKitUserContentFilter *filter = webkit_user_content_filter_store_save_from_file_finish(store, result, &error);
    if (!filter) {
        char *why = g_strdup_printf("%s %s", t->list, error ? error->message : "failed");
        say("rulesetfail", 0, why);
        g_free(why);
        g_clear_error(&error);
        taking_done(t);
        return;
    }
    use_rules(t, filter);
    webkit_user_content_filter_store_fetch_identifiers(store, NULL, listed, t);
}

static void loaded_kept(GObject *source, GAsyncResult *result, gpointer data)
{
    Taking *t = data;
    WebKitUserContentFilter *filter = webkit_user_content_filter_store_load_finish(store, result, NULL);
    if (filter) {
        use_rules(t, filter);
        taking_done(t);
        return;
    }
    GFile *file = g_file_new_for_path(t->file);
    webkit_user_content_filter_store_save_from_file(store, t->kept, file, NULL, compiled_now, t);
    g_object_unref(file);
}

/* "LIST STAMP FILE" */
static void take_rules(const char *line)
{
    char **part = g_strsplit(line, " ", 3);
    if (g_strv_length(part) == 3) {
        Taking *t = g_new0(Taking, 1);
        t->list = g_strdup(part[0]);
        t->kept = g_strconcat(part[0], "-", part[1], NULL);
        t->file = g_strdup(part[2]);
        webkit_user_content_filter_store_load(store, t->kept, NULL, loaded_kept, t);
    }
    g_strfreev(part);
}

/* picture in picture: its page, the size of its picture and the file the frames go into */
static Page *pip;
static int pip_width, pip_height, pip_fd = -1, pip_in_flight, pip_waiting, pip_w, pip_h;
static guint8 *pip_kept;
static size_t pip_bytes, pip_room;

static void send_frame(void)
{
    size_t n = (size_t)kept_w * kept_h * 4;
    waiting = 0;
    slot ^= 1;
    if (pwrite(frames_fd, kept, n, (off_t)slot * SLOT_BYTES) != (ssize_t)n) {
        kept_id = 0;
        return;
    }
    in_flight = 1;
    printf("frame %d %d %d %d\n", kept_id, slot, kept_w, kept_h);
    fflush(stdout);
}

/* the next picture goes out even if it looks like the last */
static void forget_frame(void)
{
    kept_id = 0;
    waiting = 0;
}

static void pip_send(void)
{
    if (pwrite(pip_fd, pip_kept, pip_bytes, 0) != (ssize_t)pip_bytes)
        return;
    printf("pipframe %d %d %d\n", pip->id, pip_w, pip_h);
    fflush(stdout);
    pip_in_flight = 1;
    pip_waiting = 0;
}

static void pip_rendered(WPEBuffer *buffer)
{
    GError *error = NULL;
    GBytes *bytes = wpe_buffer_import_to_pixels(buffer, &error);
    if (!bytes) {
        g_clear_error(&error);
        return;
    }
    int w = wpe_buffer_get_width(buffer), h = wpe_buffer_get_height(buffer);
    size_t n = (size_t)w * h * 4;
    if (w <= 0 || h <= 0 || n > SLOT_BYTES || g_bytes_get_size(bytes) < n)
        return;
    const guint8 *pixels = g_bytes_get_data(bytes, NULL);
    if (pip_w == w && pip_h == h && !memcmp(pip_kept, pixels, n))
        return;
    if (n > pip_room)
        pip_kept = g_realloc(pip_kept, pip_room = n);
    memcpy(pip_kept, pixels, n);
    pip_bytes = n;
    pip_w = w;
    pip_h = h;
    pip_waiting = 1;
    if (!pip_in_flight)
        pip_send();
}

static void rendered(WPEView *v, WPEBuffer *buffer, Page *page)
{
    if (page == pip) {
        pip_rendered(buffer);
        return;
    }
    if (page != shown)
        return;
    if (hand_over(page->id, v, buffer)) {
        g_object_set_data(G_OBJECT(buffer), "memrium-kept", GINT_TO_POINTER(1));
        return;
    }
    GError *error = NULL;
    GBytes *bytes = wpe_buffer_import_to_pixels(buffer, &error);
    if (!bytes) {
        fprintf(stderr, "engine: no pixels: %s\n", error ? error->message : "?");
        g_clear_error(&error);
        return;
    }
    int w = wpe_buffer_get_width(buffer), h = wpe_buffer_get_height(buffer);
    size_t n = (size_t)w * h * 4;
    if (w <= 0 || h <= 0 || n > SLOT_BYTES || g_bytes_get_size(bytes) < n)
        return;
    const guint8 *pixels = g_bytes_get_data(bytes, NULL);
    /* WebKit draws on while an animation stands still; the browser need not hear of that */
    if (kept_id == page->id && kept_w == w && kept_h == h && !memcmp(kept, pixels, n))
        return;
    if (n > kept_room)
        kept = g_realloc(kept, kept_room = n);
    memcpy(kept, pixels, n);
    kept_id = page->id;
    kept_w = w;
    kept_h = h;
    waiting = 1;
    if (!in_flight)
        send_frame();
}

static WPEModifiers modifiers(int m)
{
    int out = 0;
    if (m & 1) out |= WPE_MODIFIER_KEYBOARD_CONTROL;
    if (m & 2) out |= WPE_MODIFIER_KEYBOARD_SHIFT;
    if (m & 4) out |= WPE_MODIFIER_KEYBOARD_ALT;
    if (m & 8) out |= WPE_MODIFIER_KEYBOARD_META;
    return (WPEModifiers)out;
}

static void fit(Page *page)
{
    WPEToplevel *top = wpe_view_get_toplevel(page->view);
    if (!top)
        return;
    wpe_toplevel_scale_changed(top, scale);
    int w = page == pip ? pip_width : width, h = page == pip ? pip_height : height;
    wpe_toplevel_resize(top, w, h);
    wpe_toplevel_resized(top, w, h);
    wpe_view_resized(page->view, w, h);
}

static int site_has(Page *page, char flag);


static void show(Page *page)
{
    if (shown && shown != page) {
        wpe_view_focus_out(shown->view);
        /* a page that is to believe it is watched stays shown (its frames are not sent on) */
        if (!site_has(shown, 'a') && shown != pip)
            wpe_view_set_visible(shown->view, FALSE);
    }
    shown = page;
    forget_frame();
    wpe_view_set_visible(page->view, TRUE);
    fit(page);
    wpe_view_focus_in(page->view);
}

/* navigator.storage and the origin private file system (OPFS) are off in WPE; sites that keep their data in it (Venice,
 * web editors, sqlite in the browser) refuse to run without them */
static void enable_storage_features(WebKitSettings *settings)
{
    static const char *const wanted[] = { "StorageAPI", "StorageAPIEstimate", "FileSystem", "FileSystemWritableStream", "AccessHandle", NULL };
    WebKitFeatureList *list = webkit_settings_get_all_features();
    for (gsize i = 0; i < webkit_feature_list_get_length(list); i++) {
        WebKitFeature *feature = webkit_feature_list_get(list, i);
        const char *id = webkit_feature_get_identifier(feature);
        for (int w = 0; id && wanted[w]; w++)
            if (!strcmp(id, wanted[w]))
                webkit_settings_set_feature_enabled(settings, feature, TRUE);
    }
    webkit_feature_list_unref(list);
}

static Page *add_page(int id, WebKitWebView *related);

/* a script's alert, confirm or prompt, or "leave this page?": the script waits until the browser answers */
typedef struct {
    int page;
    WebKitScriptDialog *dialog;
} Asked;

static GHashTable *asked;
static int next_dialog = 1;

/* a permission a page waits for */
typedef struct {
    int page;
    WebKitPermissionRequest *request;
} Wanted;

static GHashTable *wanted;
static int next_wanted = 1;
static void grant(int n, int yes);

static void print_escaped(const char *text)
{
    for (const char *p = text ? text : ""; *p; p++) {
        if (*p == '\\')
            fputs("\\\\", stdout);
        else if (*p == '\n')
            fputs("\\n", stdout);
        else if (*p == '\r')
            fputs("\\r", stdout);
        else
            putchar(*p);
    }
    putchar('\n');
    fflush(stdout);
}

static gboolean script_dialog(WebKitWebView *v, WebKitScriptDialog *dialog, Page *page)
{
    WebKitScriptDialogType type = webkit_script_dialog_get_dialog_type(dialog);
    const char *kind = type == WEBKIT_SCRIPT_DIALOG_CONFIRM ? "confirm" : type == WEBKIT_SCRIPT_DIALOG_PROMPT ? "prompt"
        : type == WEBKIT_SCRIPT_DIALOG_BEFORE_UNLOAD_CONFIRM ? "leave" : "alert";
    /* "leave this page?" is not asked for a site that may not hold the user */
    if (type == WEBKIT_SCRIPT_DIALOG_BEFORE_UNLOAD_CONFIRM && site_has(page, 'h')) {
        webkit_script_dialog_confirm_set_confirmed(dialog, TRUE);
        return TRUE;
    }
    Asked *one = g_new0(Asked, 1);
    int n = next_dialog++;
    one->page = page->id;
    one->dialog = webkit_script_dialog_ref(dialog);
    g_hash_table_insert(asked, GINT_TO_POINTER(n), one);
    if (type == WEBKIT_SCRIPT_DIALOG_PROMPT) {
        printf("dialogdefault %d ", n);
        print_escaped(webkit_script_dialog_prompt_get_default_text(dialog));
    }
    printf("dialog %d %d %s ", page->id, n, kind);
    print_escaped(webkit_script_dialog_get_message(dialog));
    return TRUE;
}

static void answer(int n, int yes, const char *escaped)
{
    Asked *one = g_hash_table_lookup(asked, GINT_TO_POINTER(n));
    if (!one)
        return;
    WebKitScriptDialogType type = webkit_script_dialog_get_dialog_type(one->dialog);
    if (type == WEBKIT_SCRIPT_DIALOG_CONFIRM || type == WEBKIT_SCRIPT_DIALOG_BEFORE_UNLOAD_CONFIRM)
        webkit_script_dialog_confirm_set_confirmed(one->dialog, yes);
    if (type == WEBKIT_SCRIPT_DIALOG_PROMPT && yes) {
        char *text = g_strcompress(escaped);
        webkit_script_dialog_prompt_set_text(one->dialog, text);
        g_free(text);
    }
    webkit_script_dialog_close(one->dialog);
    webkit_script_dialog_unref(one->dialog);
    g_hash_table_remove(asked, GINT_TO_POINTER(n));
}

/* the files a page's <input type=file> waits for */
static WebKitFileChooserRequest *choosing;
static int choosing_page;

static void chose(char **paths)
{
    if (!choosing)
        return;
    if (paths && paths[0])
        webkit_file_chooser_request_select_files(choosing, (const char *const *)paths);
    else
        webkit_file_chooser_request_cancel(choosing);
    g_clear_object(&choosing);
}

static gboolean choose(WebKitWebView *v, WebKitFileChooserRequest *request, Page *page)
{
    chose(NULL);
    choosing = g_object_ref(request);
    choosing_page = page->id;
    const char *const *types = webkit_file_chooser_request_get_mime_types(request);
    char *all = types ? g_strjoinv(",", (char **)types) : g_strdup("");
    printf("choose %d %d %s\n", page->id, webkit_file_chooser_request_get_select_multiple(request) ? 1 : 0, all);
    fflush(stdout);
    g_free(all);
    return TRUE;
}

/* what a closing page still waits for is answered "no" */
static void forget_waiting(int page)
{
    if (choosing && choosing_page == page)
        chose(NULL);
    GList *numbers = g_hash_table_get_keys(asked);
    for (GList *l = numbers; l; l = l->next) {
        Asked *one = g_hash_table_lookup(asked, l->data);
        if (one->page == page)
            answer(GPOINTER_TO_INT(l->data), 0, "");
    }
    g_list_free(numbers);
}

/* downloads under way, by number */
static GHashTable *downloads;
static int next_download = 1;
/* names given out in this run: two downloads must not be given one before either file is there */
static GHashTable *taken;

typedef struct {
    int number, failed;
    gint64 told;
} Download;

static char *downloads_folder(void)
{
    const char *set = g_getenv("MEMRIUM_WEB_DOWNLOADS");
    if (!set)
        set = g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD);
    return set ? g_strdup(set) : g_build_filename(g_get_home_dir(), "Downloads", NULL);
}

static gboolean destination(WebKitDownload *download, const char *suggested, Download *one)
{
    char *folder = downloads_folder();
    g_mkdir_with_parents(folder, 0755);
    char *base = g_path_get_basename(suggested && *suggested ? suggested : "download");
    const char *start = base;
    while (*start == '.' || *start == '/')
        start++;
    char *name = g_strdup(*start ? start : "download");
    for (char *p = name; *p; p++)
        if ((unsigned char)*p < 32)
            *p = '_';
    const char *dot = strrchr(name, '.');
    int stem = dot && dot != name ? (int)(dot - name) : (int)strlen(name);
    char *path = g_build_filename(folder, name, NULL);
    for (int i = 1; g_file_test(path, G_FILE_TEST_EXISTS) || g_hash_table_contains(taken, path); i++) {
        g_free(path);
        char *other = g_strdup_printf("%.*s (%d)%s", stem, name, i, name + stem);
        path = g_build_filename(folder, other, NULL);
        g_free(other);
    }
    webkit_download_set_destination(download, path);
    printf("download %d ", one->number);
    print_escaped(path);
    g_hash_table_add(taken, path);
    g_free(name);
    g_free(base);
    g_free(folder);
    return TRUE;
}

static void received(WebKitDownload *download, guint64 length, Download *one)
{
    gint64 now = g_get_monotonic_time();
    if (now - one->told < 200000)
        return;
    one->told = now;
    printf("downloading %d %.3f %" G_GUINT64_FORMAT "\n", one->number, webkit_download_get_estimated_progress(download), webkit_download_get_received_data_length(download));
    fflush(stdout);
}

static void failed(WebKitDownload *download, GError *error, Download *one)
{
    one->failed = 1;
    say("downloadfail", one->number, error ? error->message : "failed");
}

static void finished(WebKitDownload *download, Download *one)
{
    if (!one->failed) {
        printf("downloading %d 1 %" G_GUINT64_FORMAT "\n", one->number, webkit_download_get_received_data_length(download));
        printf("downloaded %d\n", one->number);
        fflush(stdout);
    }
    g_hash_table_remove(downloads, GINT_TO_POINTER(one->number));
}

static void download_started(WebKitNetworkSession *s, WebKitDownload *download, gpointer unused)
{
    Download *one = g_new0(Download, 1);
    one->number = next_download++;
    g_hash_table_insert(downloads, GINT_TO_POINTER(one->number), g_object_ref(download));
    g_object_set_data_full(G_OBJECT(download), "memrium", one, g_free);
    g_signal_connect(download, "decide-destination", G_CALLBACK(destination), one);
    g_signal_connect(download, "received-data", G_CALLBACK(received), one);
    g_signal_connect(download, "failed", G_CALLBACK(failed), one);
    g_signal_connect(download, "finished", G_CALLBACK(finished), one);
    /* a tab that was opened only for this file has nothing to show */
    WebKitWebView *from = webkit_download_get_web_view(download);
    GHashTableIter each;
    gpointer page;
    g_hash_table_iter_init(&each, pages);
    while (from && g_hash_table_iter_next(&each, NULL, &page)) {
        Page *p = page;
        if (p->web == from && p->id >= 1000000 && !p->committed) {
            printf("closed %d\n", p->id);
            fflush(stdout);
        }
    }
}

/* what the user turned on for single sites */
typedef struct {
    char *host, *flags, *agent, *lat, *lon, *zone;
} Site;

static Site *sites;
static int site_count;

static Site *site_of(const char *uri)
{
    GUri *parsed = uri ? g_uri_parse(uri, G_URI_FLAGS_NONE, NULL) : NULL;
    const char *host = parsed ? g_uri_get_host(parsed) : NULL;
    Site *found = NULL;
    for (int i = 0; host && i < site_count && !found; i++) {
        size_t h = strlen(host), n = strlen(sites[i].host);
        if (n && h >= n && !g_ascii_strcasecmp(host + h - n, sites[i].host) && (h == n || host[h - n - 1] == '.'))
            found = &sites[i];
    }
    if (parsed)
        g_uri_unref(parsed);
    return found;
}

static int site_has(Page *page, char flag)
{
    Site *s = site_of(webkit_web_view_get_uri(page->web));
    return s && strchr(s->flags, flag);
}

/* what sites were told about notifications, so that `Notification.permission` says it before they ask again */
static void notification_permissions(WebKitWebContext *context, gpointer unused)
{
    GList *yes = NULL, *no = NULL;
    for (int i = 0; i < site_count; i++) {
        int allowed = strchr(sites[i].flags, 'n') != NULL;
        if (!allowed && !strchr(sites[i].flags, 'm'))
            continue;
        /* (the browser keeps a site without its "www.") */
        const char *before[] = { "", "www." };
        for (int w = 0; w < 2; w++) {
            char *host = g_strconcat(before[w], sites[i].host, NULL);
            WebKitSecurityOrigin *origin = webkit_security_origin_new("https", host, 0);
            if (allowed)
                yes = g_list_prepend(yes, origin);
            else
                no = g_list_prepend(no, origin);
            g_free(host);
        }
    }
    webkit_web_context_initialize_notification_permissions(context, yes, no);
    g_list_free_full(yes, (GDestroyNotify)webkit_security_origin_unref);
    g_list_free_full(no, (GDestroyNotify)webkit_security_origin_unref);
}

/* one feature of sites.js, on the sites that have it turned on */
static void add_feature(Page *page, const char *call, char **hosts, char **but, WebKitUserContentInjectedFrames frames, WebKitUserScriptInjectionTime when)
{
    char *source = g_strconcat(sites_js, call, NULL);
    WebKitUserScript *script = webkit_user_script_new(source, frames, when, (const char *const *)hosts, (const char *const *)but);
    webkit_user_content_manager_add_script(page->content, script);
    webkit_user_script_unref(script);
    g_free(source);
}

/* the theme's ground, ink and accent as sites.js takes them; empty until the browser has said */
static char palette[96];
static int colours[9] = { 250, 250, 250, 30, 30, 30, 40, 110, 220 };
/* every page is painted with them, not only those of the sites that asked */
static int paint_all;

static int painted(Page *page)
{
    return site_has(page, 't') || (paint_all && !site_has(page, 'd') && !site_has(page, 'o'));
}

/* the page as it is open now is painted, or given its own colours back */
static void repaint(Page *page)
{
    if (!*palette)
        return;
    char *source = g_strdup_printf("%s(\"theme\", %s);", sites_js, painted(page) ? palette : "null");
    webkit_web_view_evaluate_javascript(page->web, source, -1, NULL, NULL, NULL, NULL, NULL);
    g_free(source);
}

static void equip(Page *page)
{
    static const struct { char flag; const char *name; } features[] = { { 'c', "copy" }, { 'p', "paste" }, { 'a', "awake" }, { 'h', "nohold" }, { 'd', "dark" }, { 't', "theme" }, { 'f', "tabfull" }, { 's', "hidescreen" } };
    webkit_user_content_manager_remove_all_scripts(page->content);
    webkit_user_content_manager_add_script(page->content, selection);
    webkit_user_content_manager_add_script(page->content, passwords);
    add_feature(page, "(\"listen\");", NULL, NULL, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES, WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START);
    for (size_t f = 0; f < G_N_ELEMENTS(features); f++) {
        GPtrArray *hosts = g_ptr_array_new_with_free_func(g_free);
        for (int i = 0; i < site_count; i++)
            if (strchr(sites[i].flags, features[f].flag))
                g_ptr_array_add(hosts, g_strdup_printf("*://*.%s/*", sites[i].host));
        int themed = features[f].flag == 't';
        /* painting every page: the script goes everywhere but to the sites left as they are */
        int everywhere = themed && paint_all;
        GPtrArray *but = g_ptr_array_new_with_free_func(g_free);
        for (int i = 0; everywhere && i < site_count; i++)
            if (strchr(sites[i].flags, 'd') || strchr(sites[i].flags, 'o'))
                g_ptr_array_add(but, g_strdup_printf("*://*.%s/*", sites[i].host));
        g_ptr_array_add(but, NULL);
        if ((hosts->len || everywhere) && !(themed && !*palette)) {
            g_ptr_array_add(hosts, NULL);
            char *call = themed ? g_strdup_printf("(\"theme\", %s);", palette) : g_strdup_printf("(\"%s\");", features[f].name);
            /* darkness is judged once the page is there, and its frames are turned back by it */
            int dark = features[f].flag == 'd';
            add_feature(page, call, everywhere ? NULL : (char **)hosts->pdata, everywhere ? (char **)but->pdata : NULL, themed ? WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES : dark ? WEBKIT_USER_CONTENT_INJECT_TOP_FRAME : WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
                        dark || themed ? WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_END : WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START);
            g_free(call);
        }
        g_ptr_array_free(hosts, TRUE);
        g_ptr_array_free(but, TRUE);
    }
    for (int i = 0; i < site_count; i++) {
        if (!strcmp(sites[i].zone, "-"))
            continue;
        char *hosts[] = { g_strdup_printf("*://*.%s/*", sites[i].host), NULL };
        char *call = g_strdup_printf("(\"place\", [%s, %s, \"%s\"]);", sites[i].lat, sites[i].lon, sites[i].zone);
        add_feature(page, call, hosts, NULL, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES, WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START);
        g_free(call);
        g_free(hosts[0]);
    }
}

/* the browser a site is told it talks to; TRUE: that changed */
static int disguise(Page *page, const char *uri)
{
    Site *s = site_of(uri);
    const char *agent = !s ? NULL
        : !strcmp(s->agent, "chrome") ? "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/141.0.0.0 Safari/537.36"
        : !strcmp(s->agent, "android") ? "Mozilla/5.0 (Linux; Android 14; K) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/141.0.0.0 Mobile Safari/537.36"
        : !strcmp(s->agent, "iphone") ? "Mozilla/5.0 (iPhone; CPU iPhone OS 18_5 like Mac OS X) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/18.5 Mobile/15E148 Safari/604.1"
        : NULL;
    const char *before = g_object_get_data(G_OBJECT(page->web), "memrium-agent");
    if (before == agent)
        return 0;
    g_object_set_data(G_OBJECT(page->web), "memrium-agent", (gpointer)agent);
    webkit_settings_set_user_agent(webkit_web_view_get_settings(page->web), agent);
    return 1;
}

/* the page goes back from the picture-in-picture to being a tab */
static void pip_leave(void)
{
    Page *page = pip;
    if (!page)
        return;
    pip = NULL;
    pip_waiting = 0;
    webkit_web_view_evaluate_javascript(page->web, "document.exitFullscreen()", -1, NULL, NULL, NULL, NULL, NULL);
    if (page != shown)
        wpe_view_set_visible(page->view, FALSE);
    else
        forget_frame();
    fit(page);
}

static void pip_filled(GObject *source, GAsyncResult *result, gpointer id)
{
    JSCValue *value = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(source), result, NULL);
    char *told = value && jsc_value_is_string(value) ? jsc_value_to_string(value) : g_strdup("");
    if (*told)
        say("pipplays", GPOINTER_TO_INT(id), told);
    else {
        /* nothing to show */
        if (pip && pip->id == GPOINTER_TO_INT(id))
            pip_leave();
        say("pipend", GPOINTER_TO_INT(id), "");
    }
    g_free(told);
    if (value)
        g_object_unref(value);
}

/* the text of the page in front, for AiInBrowser */
static void text_filled(GObject *source, GAsyncResult *result, gpointer id)
{
    JSCValue *value = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(source), result, NULL);
    char *text = value && jsc_value_is_string(value) ? jsc_value_to_string(value) : g_strdup("");
    printf("pagetext %d ", GPOINTER_TO_INT(id));
    print_escaped(text);
    g_free(text);
    if (value)
        g_object_unref(value);
}

/* how many places the marks of AiInBrowser were painted in */
static void marks_done(GObject *source, GAsyncResult *result, gpointer id)
{
    JSCValue *value = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(source), result, NULL);
    char *n = value && jsc_value_is_string(value) ? jsc_value_to_string(value) : g_strdup("0");
    say("marked", GPOINTER_TO_INT(id), n);
    g_free(n);
    if (value)
        g_object_unref(value);
}

static void take_sites(const char *line)
{
    for (int i = 0; i < site_count; i++) {
        g_free(sites[i].host);
        g_free(sites[i].flags);
        g_free(sites[i].agent);
        g_free(sites[i].lat);
        g_free(sites[i].lon);
        g_free(sites[i].zone);
    }
    site_count = 0;
    char **each = g_strsplit(line, " ", -1);
    sites = g_renew(Site, sites, g_strv_length(each) + 1);
    for (char **e = each; *e; e++) {
        char **f = g_strsplit(*e, "|", -1);
        if (g_strv_length(f) == 6 && *f[0])
            sites[site_count++] = (Site){ g_strdup(f[0]), g_strdup(f[1]), g_strdup(f[2]), g_strdup(f[3]), g_strdup(f[4]), g_strdup(f[5]) };
        g_strfreev(f);
    }
    g_strfreev(each);
    GHashTableIter all;
    gpointer page;
    g_hash_table_iter_init(&all, pages);
    while (g_hash_table_iter_next(&all, NULL, &page)) {
        equip(page);
        disguise(page, webkit_web_view_get_uri(((Page *)page)->web));
    }
}

/* the page's big icon: "icon:URL" of an apple-touch-icon, else "manifest:URL" of the page's manifest, which the browser reads
 * (WebKit loads favicons only; and a script's result cannot be a promise here) */
static const char *const touch_icon_js =
    "(()=>{const px=t=>parseInt(String(t||'').split(/[ x]/)[0])||0;let best='',bs=0;"
    "for(const l of document.querySelectorAll('link[rel~=\"apple-touch-icon\"],link[rel~=\"apple-touch-icon-precomposed\"]')){"
    "const s=px(l.sizes&&l.sizes[0])||152;if(l.href&&s>=bs){bs=s;best=l.href}}"
    "if(best)return 'icon:'+best;const m=document.querySelector('link[rel=\"manifest\"]');"
    "return m&&m.href?'manifest:'+m.href:''})()";

static void touch_icon_found(GObject *source, GAsyncResult *result, gpointer id)
{
    JSCValue *value = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(source), result, NULL);
    char *url = value && jsc_value_is_string(value) ? jsc_value_to_string(value) : NULL;
    if (url && (g_str_has_prefix(url, "icon:http") || g_str_has_prefix(url, "manifest:http")) && !strpbrk(url, " \n\r"))
        say("touchicon", GPOINTER_TO_INT(id), url);
    g_free(url);
    if (value)
        g_object_unref(value);
}

static void unask(int page);

static void load_changed(WebKitWebView *v, WebKitLoadEvent event, Page *page)
{
    if (event == WEBKIT_LOAD_COMMITTED)
        unask(page->id);
    /* the first load after a crash is the page that says so; any later one is the site again */
    if (event == WEBKIT_LOAD_STARTED && page->down)
        page->down = page->down == 1 ? 2 : 0;
    if (event == WEBKIT_LOAD_FINISHED) {
        const char *uri = webkit_web_view_get_uri(v);
        if (uri && (g_str_has_prefix(uri, "https://") || g_str_has_prefix(uri, "http://")))
            webkit_web_view_evaluate_javascript(v, touch_icon_js, -1, NULL, NULL, NULL, touch_icon_found, GINT_TO_POINTER(page->id));
    }
    /* where it goes now may be a site left alone, or no longer one */
    if (event != WEBKIT_LOAD_FINISHED && allowed(page) != page->blocking)
        refill(page);
    /* (the first request has left already: it is made again as the other browser) */
    if (event != WEBKIT_LOAD_FINISHED && event != WEBKIT_LOAD_COMMITTED && disguise(page, webkit_web_view_get_uri(v))) {
        char *uri = g_strdup(webkit_web_view_get_uri(v));
        webkit_web_view_load_uri(v, uri);
        g_free(uri);
    }
    if (event == WEBKIT_LOAD_COMMITTED)
        page->committed = 1;
}

/* a response that is a file to keep rather than a page to show */
static gboolean decide_response(WebKitPolicyDecision *decision)
{
    WebKitResponsePolicyDecision *r = WEBKIT_RESPONSE_POLICY_DECISION(decision);
    WebKitURIResponse *response = webkit_response_policy_decision_get_response(r);
    SoupMessageHeaders *headers = webkit_uri_response_get_http_headers(response);
    const char *how = headers ? soup_message_headers_get_one(headers, "Content-Disposition") : NULL;
    int attachment = how && !g_ascii_strncasecmp(how, "attachment", 10);
    int supported = webkit_response_policy_decision_is_mime_type_supported(r);
    if (supported && !attachment)
        return FALSE;
    const char *mime = webkit_uri_response_get_mime_type(response);
    /* a page the server sent as a page is shown, whatever WebKit says of its type: only a server that says "attachment"
     * makes a file of it (YouTube's front page was once kept as "download (5)") */
    int main_page = webkit_response_policy_decision_is_main_frame_main_resource(r);
    /* (a service worker may hand the page over with no type at all: that is a page as well, WebKit finds out which) */
    int page = (mime && (!g_ascii_strncasecmp(mime, "text/html", 9) || !g_ascii_strncasecmp(mime, "application/xhtml+xml", 21))) || (main_page && (!mime || !*mime));
    fprintf(stderr, "engine: response to download? %s type=%s supported=%d attachment=%d main=%d -> %s\n", webkit_uri_response_get_uri(response), mime ? mime : "-", supported, attachment,
        main_page, page && !attachment ? "shown" : "download");
    if (page && !attachment)
        return FALSE;
    webkit_policy_decision_download(decision);
    return TRUE;
}

/* how often a page's process may die within a minute and still have the page saying so put in its place: that page is
 * drawn by a process too, and one that dies over it must not be started for ever */
#define CRASHES_SHOWN 3

/* in place of a page whose process died: what happened, and a link that loads the address again. The address and the
 * name stay, so the tab, the history and `reload` are as before; nothing is loaded again by itself. */
static void crash_page(Page *page, const char *why)
{
    const char *uri = webkit_web_view_get_uri(page->web);
    const char *title = webkit_web_view_get_title(page->web);
    char *address = g_strdup(uri ? uri : "about:blank");
    char *ground = g_strdup_printf("rgb(%d,%d,%d)", colours[0], colours[1], colours[2]);
    char *ink = g_strdup_printf("rgb(%d,%d,%d)", colours[3], colours[4], colours[5]);
    char *accent = g_strdup_printf("rgb(%d,%d,%d)", colours[6], colours[7], colours[8]);
    char *html = g_markup_printf_escaped("<!DOCTYPE html><meta charset=\"utf-8\"><title>%s</title>"
        "<style>html{background:%s;color:%s}body{font:15px system-ui,sans-serif;text-align:center;margin:28vh 24px 0}"
        "h1{font-size:22px}p{opacity:.75}a{display:inline-block;margin-top:12px;padding:8px 22px;border-radius:18px;"
        "border:1px solid %s;color:%s;text-decoration:none}</style>"
        "<h1>This page crashed</h1><p>%s</p><a href=\"%s\">Reload</a>",
        title ? title : "", ground, ink, accent, accent, why, address);
    page->down = 1;
    webkit_web_view_load_alternate_html(page->web, html, address, NULL);
    g_free(html);
    g_free(address);
    g_free(ground);
    g_free(ink);
    g_free(accent);
}

static void crashed(WebKitWebView *v, WebKitWebProcessTerminationReason reason, Page *page)
{
    fprintf(stderr, "engine: the process of page %d died (%d)\n", page->id, (int)reason);
    /* what the dead page asked or took is over */
    forget_waiting(page->id);
    if (pip == page) {
        pip = NULL;
        pip_waiting = 0;
        fit(page);
        say("pipend", page->id, "");
    }
    say("fullscreen", page->id, "0");
    gint64 now = g_get_monotonic_time();
    if (now - page->crashed_since > 60 * G_USEC_PER_SEC) {
        page->crashed_since = now;
        page->crashes = 0;
    }
    if (++page->crashes > CRASHES_SHOWN)
        return;
    if (page == shown)
        forget_frame();
    crash_page(page, reason == WEBKIT_WEB_PROCESS_EXCEEDED_MEMORY_LIMIT ? "It took too much memory." : "The process that drew it stopped.");
}

/* memory.h */
static GHashTable *told_memory;
static void forget_memory(int id);

static void close_page(Page *page)
{
    unask(page->id);
    forget_memory(page->id);
    forget_waiting(page->id);
    if (pip == page)
        pip = NULL;
    if (shown == page)
        shown = NULL;
    g_hash_table_foreach_remove(held, of_view, page->view);
    g_signal_handlers_disconnect_by_data(page->view, page);
    g_signal_handlers_disconnect_by_data(page->web, page);
    g_signal_handlers_disconnect_by_data(webkit_web_view_get_find_controller(page->web), page);
    WebKitWebView *web = page->web;
    g_hash_table_remove(pages, GINT_TO_POINTER(page->id));
    g_object_unref(web);
}

static void deliver(WPEEvent *event)
{
    wpe_view_event(shown->view, event);
    wpe_event_unref(event);
}

static void fill_clipboard(const char *escaped);

/* the colours of selected text; a style sheet takes effect in open pages at once */
/* how selected text is marked: rounded or the page's own way, and whether the shape moves */
static int marks_round = 1, marks_move = 1, accent_rgb[3] = { -1, -1, -1 };

static void accent(int r, int g, int b)
{
    accent_rgb[0] = r;
    accent_rgb[1] = g;
    accent_rgb[2] = b;
    char *css = g_strdup_printf(
        "::selection { background-color: rgba(%d, %d, %d, 0.35) !important; }"
        "html[data-memrium-selection] ::selection { background-color: transparent !important; }"
        "memrium-selection { all: initial !important; display: block !important; position: absolute !important; left: 0 !important; top: 0 !important;"
        " width: 0 !important; height: 0 !important; pointer-events: none !important; -webkit-user-select: none !important;"
        " z-index: 2147483647 !important; opacity: 0.34 !important; mix-blend-mode: multiply !important; }"
        "memrium-selection[data-light] { mix-blend-mode: screen !important; }"
        "memrium-selection svg { all: initial !important; display: block !important; position: absolute !important; left: 0 !important; top: 0 !important;"
        " width: 1px !important; height: 1px !important; overflow: visible !important; pointer-events: none !important; }"
        "memrium-selection path { fill: rgb(%d, %d, %d) !important; fill-rule: nonzero !important; stroke: none !important; }",
        r, g, b, r, g, b);
    if (!marks_round || !marks_move) {
        char *more = g_strdup_printf("%shtml { --memrium-selection: %s !important; }", css, marks_round ? "still" : "off");
        g_free(css);
        css = more;
    }
    if (sheet)
        webkit_user_style_sheet_unref(sheet);
    sheet = webkit_user_style_sheet_new(css, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES, WEBKIT_USER_STYLE_LEVEL_USER, NULL, NULL);
    GHashTableIter each;
    gpointer page;
    g_hash_table_iter_init(&each, pages);
    while (g_hash_table_iter_next(&each, NULL, &page)) {
        webkit_user_content_manager_remove_all_style_sheets(((Page *)page)->content);
        webkit_user_content_manager_add_style_sheet(((Page *)page)->content, sheet);
    }
    g_free(css);
}

#include "snap.h"
#include "watch.h"

/* passwords.js has something to say of a sign-in form (JSON.stringify leaves no line breaks in it) */
static void login_said(WebKitUserContentManager *manager, JSCValue *value, Page *page)
{
    char *what = jsc_value_to_string(value);
    if (what && !strpbrk(what, "\r\n") && strlen(what) < 8192) {
        printf("login %d %s\n", page->id, what);
        fflush(stdout);
    }
    g_free(what);
}

/* "cookie \t domain \t path \t expires \t secure \t httponly \t samesite \t name \t value": one brought from another browser */
static void take_cookie(const char *line)
{
    char **part = g_strsplit(line, "\t", 8);
    if (g_strv_length(part) == 8 && *part[0] && *part[6]) {
        SoupCookie *cookie = soup_cookie_new(part[6], part[7], part[0], part[1], -1);
        gint64 expires = g_ascii_strtoll(part[2], NULL, 10);
        if (expires > 0) {
            GDateTime *at = g_date_time_new_from_unix_utc(expires);
            if (at) {
                soup_cookie_set_expires(cookie, at);
                g_date_time_unref(at);
            }
        }
        soup_cookie_set_secure(cookie, *part[3] == '1');
        soup_cookie_set_http_only(cookie, *part[4] == '1');
        soup_cookie_set_same_site_policy(cookie, *part[5] == '2' ? SOUP_SAME_SITE_POLICY_STRICT : *part[5] == '1' ? SOUP_SAME_SITE_POLICY_LAX : SOUP_SAME_SITE_POLICY_NONE);
        webkit_cookie_manager_add_cookie(webkit_network_session_get_cookie_manager(session), cookie, NULL, NULL, NULL);
        soup_cookie_free(cookie);
    }
    g_strfreev(part);
}

static void command(char *line)
{
    static int buttons;
    guint32 now = (guint32)(g_get_monotonic_time() / 1000);
    double x, y, dx, dy;
    int a, b, c, m, w, h;
    if (sscanf(line, "open %d", &a) == 1) {
        if (!g_hash_table_lookup(pages, GINT_TO_POINTER(a)))
            show(add_page(a, NULL));
        return;
    }
    if (sscanf(line, "show %d", &a) == 1 || sscanf(line, "close %d", &a) == 1) {
        Page *page = g_hash_table_lookup(pages, GINT_TO_POINTER(a));
        if (page)
            line[0] == 's' ? show(page) : close_page(page);
        return;
    }
    if (sscanf(line, "answer %d %d%n", &a, &b, &c) == 2) {
        answer(a, b != 0, line[c] == ' ' ? line + c + 1 : "");
        return;
    }
    if (sscanf(line, "grant %d %d", &a, &b) == 2) {
        grant(a, b != 0);
        return;
    }
    if (sscanf(line, "block %d", &a) == 1) {
        block_on = a != 0;
        refill_all();
        return;
    }
    if (g_str_has_prefix(line, "excepts")) {
        g_strfreev(excepts);
        excepts = g_strsplit(line + 7, " ", -1);
        refill_all();
        return;
    }
    if (g_str_has_prefix(line, "lang ")) {
        char **tags = g_strsplit(line + 5, " ", -1);
        webkit_web_context_set_preferred_languages(webkit_web_context_get_default(), (const char *const *)tags);
        g_strfreev(tags);
        return;
    }
    if (g_str_has_prefix(line, "sites")) {
        take_sites(line + 5);
        return;
    }
    int k[9];
    if (sscanf(line, "palette %d %d %d %d %d %d %d %d %d", &k[0], &k[1], &k[2], &k[3], &k[4], &k[5], &k[6], &k[7], &k[8]) == 9) {
        for (int i = 0; i < 9; i++)
            k[i] = CLAMP(k[i], 0, 255);
        memcpy(colours, k, sizeof colours);
        g_snprintf(palette, sizeof palette, "[[%d,%d,%d],[%d,%d,%d],[%d,%d,%d]]", k[0], k[1], k[2], k[3], k[4], k[5], k[6], k[7], k[8]);
        GHashTableIter all;
        gpointer page;
        g_hash_table_iter_init(&all, pages);
        while (g_hash_table_iter_next(&all, NULL, &page)) {
            equip(page);
            /* pages open now are painted anew */
            if (painted(page))
                repaint(page);
        }
        return;
    }
    if (sscanf(line, "paint %d", &a) == 1) {
        if (paint_all == (a != 0))
            return;
        paint_all = a != 0;
        GHashTableIter all;
        gpointer page;
        g_hash_table_iter_init(&all, pages);
        while (g_hash_table_iter_next(&all, NULL, &page)) {
            equip(page);
            repaint(page);
        }
        return;
    }
    if (g_str_has_prefix(line, "rules ")) {
        take_rules(line + 6);
        return;
    }
    if (!strncmp(line, "chosen", 6)) {
        char **paths = g_strsplit(line + 6, "\t", -1);
        /* (the first piece is what stands before the first tab: nothing) */
        chose(paths[0] ? paths + 1 : NULL);
        g_strfreev(paths);
        return;
    }
    if (sscanf(line, "cancel %d", &a) == 1) {
        WebKitDownload *one = g_hash_table_lookup(downloads, GINT_TO_POINTER(a));
        if (one)
            webkit_download_cancel(one);
        return;
    }
    if (g_str_has_prefix(line, "cookie\t")) {
        take_cookie(line + 7);
        return;
    }
    if (g_str_has_prefix(line, "clip ")) {
        /* g_strcompress would also read other escapes, which the browser never writes */
        fill_clipboard(line + 5);
        return;
    }
    if (sscanf(line, "marks %d %d", &a, &b) == 2) {
        marks_round = a != 0;
        marks_move = b != 0;
        if (accent_rgb[0] >= 0)
            accent(accent_rgb[0], accent_rgb[1], accent_rgb[2]);
        return;
    } else if (sscanf(line, "accent %d %d %d", &a, &b, &c) == 3) {
        accent(CLAMP(a, 0, 255), CLAMP(b, 0, 255), CLAMP(c, 0, 255));
        return;
    }
    if (watch_command(line))
        return;
    if (!strcmp(line, "snap")) {
        snap();
        return;
    }
    if (!strcmp(line, "ack")) {
        in_flight = 0;
        if (waiting)
            send_frame();
        return;
    }
    if (sscanf(line, "release %d", &a) == 1) {
        give_back(a);
        return;
    }
    if (sscanf(line, "share %d%n", &a, &b) == 1) {
        sharing = a && buffers_fd >= 0 && want_formats(display, line + b);
        if (sharing) {
            GHashTableIter each;
            gpointer page;
            g_hash_table_iter_init(&each, pages);
            while (g_hash_table_iter_next(&each, NULL, &page))
                tell_formats(((Page *)page)->view);
        } else {
            /* the browser cannot show them: all are the engine's again, and the page is drawn anew */
            GList *numbers = g_hash_table_get_keys(held);
            for (GList *l = numbers; l; l = l->next)
                give_back(GPOINTER_TO_INT(l->data));
            g_list_free(numbers);
            forget_frame();
            if (shown) {
                height -= 1;
                fit(shown);
                height += 1;
                fit(shown);
            }
        }
        return;
    }
    if (sscanf(line, "size %d %d %lf", &w, &h, &x) == 3) {
        if (w > 0 && h > 0 && x > 0) {
            width = w;
            height = h;
            scale = x;
            if (pip)
                fit(pip);
            if (shown && shown != pip)
                fit(shown);
        }
        return;
    }
    if (sscanf(line, "pip %d %d %d", &a, &w, &h) == 3) {
        Page *page = g_hash_table_lookup(pages, GINT_TO_POINTER(a));
        if (!page || w <= 0 || h <= 0)
            return;
        pip_width = MIN(w, 1920);
        pip_height = MIN(h, 1080);
        if (page == pip) {
            fit(page);
            return;
        }
        pip_leave();
        pip = page;
        pip_w = pip_h = pip_in_flight = pip_waiting = 0;
        wpe_view_set_visible(page->view, TRUE);
        fit(page);
        char *script = g_strconcat(sites_js, "(\"fill\");", NULL);
        webkit_web_view_evaluate_javascript(page->web, script, -1, NULL, NULL, NULL, pip_filled, GINT_TO_POINTER(a));
        g_free(script);
        return;
    }
    if (!strcmp(line, "pip 0")) {
        pip_leave();
        return;
    }
    if (!strcmp(line, "pipack")) {
        pip_in_flight = 0;
        if (pip && pip_waiting)
            pip_send();
        return;
    }
    if (g_str_has_prefix(line, "pipdo ")) {
        if (!pip)
            return;
        const char *what = line + 6;
        int toggle = !strcmp(what, "toggle");
        if (!toggle && strcmp(what, "back") && strcmp(what, "forward"))
            return;
        char *script = g_strconcat(sites_js, toggle ? "(\"toggle\");" : "(\"video\", \"", toggle ? "" : what, toggle ? "" : "\");", NULL);
        webkit_web_view_evaluate_javascript(pip->web, script, -1, NULL, NULL, NULL, toggle ? pip_filled : NULL, GINT_TO_POINTER(pip->id));
        g_free(script);
        return;
    }
    if (!shown)
        return;
    WebKitWebView *web = shown->web;
    WPEView *view = shown->view;
    if (g_str_has_prefix(line, "load ")) {
        webkit_web_view_load_uri(web, line + 5);
    } else if (!strcmp(line, "back")) {
        webkit_web_view_go_back(web);
    } else if (!strcmp(line, "forward")) {
        webkit_web_view_go_forward(web);
    } else if (!strcmp(line, "reload")) {
        webkit_web_view_reload(web);
    } else if (!strcmp(line, "pagetext")) {
        char *script = g_strconcat(sites_js, "(\"pagetext\");", NULL);
        webkit_web_view_evaluate_javascript(web, script, -1, NULL, NULL, NULL, text_filled, GINT_TO_POINTER(shown->id));
        g_free(script);
    } else if (!strcmp(line, "unmark")) {
        char *script = g_strconcat(sites_js, "(\"unmark\");", NULL);
        webkit_web_view_evaluate_javascript(web, script, -1, NULL, NULL, NULL, NULL, NULL);
        g_free(script);
    } else if (g_str_has_prefix(line, "mark ")) {
        /* JSON the browser made itself from a checked list; a script takes it as it stands */
        char *script = g_strconcat(sites_js, "(\"mark\", ", line + 5, ");", NULL);
        webkit_web_view_evaluate_javascript(web, script, -1, NULL, NULL, NULL, marks_done, GINT_TO_POINTER(shown->id));
        g_free(script);
    } else if (!strcmp(line, "apply theme")) {
        if (*palette) {
            char *source = g_strdup_printf("%s(\"theme\", %s);", sites_js, palette);
            webkit_web_view_evaluate_javascript(web, source, -1, NULL, NULL, NULL, NULL, NULL);
            g_free(source);
        }
    } else if (g_str_has_prefix(line, "apply ")) {
        /* a feature turned on for the site in front takes hold in the page already open (the main frame; a frame inside
           has it at the next load) */
        static const char *const known[] = { "copy", "paste", "awake", "nohold", "dark", "hidescreen" };
        for (size_t k = 0; k < G_N_ELEMENTS(known); k++) {
            if (strcmp(line + 6, known[k]))
                continue;
            char *source = g_strdup_printf("%s(\"%s\");", sites_js, known[k]);
            webkit_web_view_evaluate_javascript(web, source, -1, NULL, NULL, NULL, NULL, NULL);
            g_free(source);
        }
    } else if (!strcmp(line, "hardreload")) {
        webkit_web_view_reload_bypass_cache(web);
    } else if (sscanf(line, "zoom %lf", &x) == 1) {
        webkit_web_view_set_zoom_level(web, CLAMP(x, 0.25, 5.0));
    } else if (g_str_has_prefix(line, "find ")) {
        webkit_find_controller_search(webkit_web_view_get_find_controller(web), line + 5, WEBKIT_FIND_OPTIONS_CASE_INSENSITIVE | WEBKIT_FIND_OPTIONS_WRAP_AROUND, 1000);
    } else if (!strcmp(line, "findnext")) {
        webkit_find_controller_search_next(webkit_web_view_get_find_controller(web));
    } else if (!strcmp(line, "findprev")) {
        webkit_find_controller_search_previous(webkit_web_view_get_find_controller(web));
    } else if (!strcmp(line, "findend")) {
        webkit_find_controller_search_finish(webkit_web_view_get_find_controller(web));
    } else if (g_str_has_prefix(line, "edit ")) {
        webkit_web_view_execute_editing_command(web, line + 5);
    } else if (g_str_has_prefix(line, "quotes ")) {
        /* the passages kept in Notes (a list in JSON), to be marked on the page */
        char *script = g_strconcat(quotes_js, "(", line + 7, ");", NULL);
        webkit_web_view_evaluate_javascript(web, script, -1, "memrium", NULL, NULL, NULL, NULL);
        g_free(script);
    } else if (g_str_has_prefix(line, "fill ")) {
        /* a saved sign-in, as JSON: handed over as a value, never made into script */
        GVariantDict arguments;
        g_variant_dict_init(&arguments, NULL);
        g_variant_dict_insert(&arguments, "what", "s", line + 5);
        webkit_web_view_call_async_javascript_function(web, "window.memriumFill && window.memriumFill(JSON.parse(what))", -1,
            g_variant_dict_end(&arguments), "memrium", NULL, NULL, NULL, NULL);
    } else if (g_str_has_prefix(line, "video ")) {
        /* (the word goes into the script as it is: letters only) */
        const char *what = line + 6;
        if (strspn(what, "abcdefghijklmnopqrstuvwxyz") != strlen(what))
            return;
        char *script = g_strconcat(sites_js, "(\"video\", \"", what, "\");", NULL);
        webkit_web_view_evaluate_javascript(web, script, -1, NULL, NULL, NULL, NULL, NULL);
        g_free(script);
    } else if (!strcmp(line, "unclutter")) {
        char *script = g_strconcat(sites_js, "(\"unclutter\");", NULL);
        webkit_web_view_evaluate_javascript(web, script, -1, NULL, NULL, NULL, NULL, NULL);
        g_free(script);
    } else if (!strcmp(line, "unfullscreen")) {
        webkit_web_view_evaluate_javascript(web, "document.exitFullscreen()", -1, NULL, NULL, NULL, NULL, NULL);
    } else if (!strcmp(line, "stop")) {
        webkit_web_view_stop_loading(web);
    } else if (sscanf(line, "move %lf %lf %d", &x, &y, &m) == 3) {
        deliver(wpe_event_pointer_move_new(WPE_EVENT_POINTER_MOVE, view, WPE_INPUT_SOURCE_MOUSE, now, (WPEModifiers)(modifiers(m) | buttons), x, y, 0, 0));
    } else if (sscanf(line, "button %d %lf %lf %d %d", &a, &x, &y, &b, &m) == 5) {
        int bit = b == 1 ? WPE_MODIFIER_POINTER_BUTTON1 : b == 2 ? WPE_MODIFIER_POINTER_BUTTON2 : b == 3 ? WPE_MODIFIER_POINTER_BUTTON3 : 0;
        buttons = a ? buttons | bit : buttons & ~bit;
        guint count = a ? wpe_view_compute_press_count(view, x, y, b, now) : 0;
        deliver(wpe_event_pointer_button_new(a ? WPE_EVENT_POINTER_DOWN : WPE_EVENT_POINTER_UP, view, WPE_INPUT_SOURCE_MOUSE, now, (WPEModifiers)(modifiers(m) | buttons), b, x, y, count));
    } else if (sscanf(line, "scroll %lf %lf %lf %lf %d %d", &x, &y, &dx, &dy, &c, &m) == 6) {
        deliver(wpe_event_scroll_new(view, c ? WPE_INPUT_SOURCE_TOUCHPAD : WPE_INPUT_SOURCE_MOUSE, now, modifiers(m), dx, dy, c, FALSE, x, y));
    } else if (sscanf(line, "key %d %d %d %d", &a, &b, &c, &m) == 4) {
        deliver(wpe_event_keyboard_new(a ? WPE_EVENT_KEYBOARD_KEY_DOWN : WPE_EVENT_KEYBOARD_KEY_UP, view, WPE_INPUT_SOURCE_KEYBOARD, now, modifiers(m), b, c));
    }
}

static gboolean input(GIOChannel *channel, GIOCondition condition, gpointer unused)
{
    char *line = NULL;
    GIOStatus status;
    while ((status = g_io_channel_read_line(channel, &line, NULL, NULL, NULL)) == G_IO_STATUS_NORMAL) {
        /* only the end of the line: a pasted text may end in spaces */
        line[strcspn(line, "\n")] = 0;
        command(line);
        g_clear_pointer(&line, g_free);
    }
    if (status == G_IO_STATUS_EOF || status == G_IO_STATUS_ERROR) {
        g_main_loop_quit(loop);
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

static void history(Page *page)
{
    printf("history %d %d %d\n", page->id, webkit_web_view_can_go_back(page->web), webkit_web_view_can_go_forward(page->web));
    fflush(stdout);
}

/* the colour a page asks its surroundings to be (<meta name="theme-color">); a line with no numbers: none */
static void tell_theme(Page *page)
{
    WebKitColor c;
    if (webkit_web_view_get_theme_color(page->web, &c) && c.alpha > 0.5)
        printf("theme %d %d %d %d\n", page->id, (int)(c.red * 255 + 0.5), (int)(c.green * 255 + 0.5), (int)(c.blue * 255 + 0.5));
    else
        printf("theme %d\n", page->id);
    fflush(stdout);
}

static void changed(GObject *object, GParamSpec *spec, Page *page)
{
    const char *name = g_param_spec_get_name(spec);
    if (!strcmp(name, "theme-color")) {
        tell_theme(page);
    } else if (!strcmp(name, "title")) {
        say("title", page->id, webkit_web_view_get_title(page->web));
    } else if (!strcmp(name, "uri")) {
        say("uri", page->id, webkit_web_view_get_uri(page->web));
        history(page);
    } else if (!strcmp(name, "estimated-load-progress")) {
        printf("progress %d %.3f\n", page->id, webkit_web_view_get_estimated_load_progress(page->web));
        fflush(stdout);
    } else if (!strcmp(name, "is-playing-audio")) {
        printf("audio %d %d\n", page->id, webkit_web_view_is_playing_audio(page->web));
        fflush(stdout);
    } else if (!strcmp(name, "is-loading")) {
        printf("loading %d %d\n", page->id, webkit_web_view_is_loading(page->web));
        tell_theme(page);
        history(page);
    }
}

static void target(WebKitWebView *v, WebKitHitTestResult *hit, guint mods, Page *page)
{
    int link = webkit_hit_test_result_context_is_link(hit);
    say("pointer", page->id, link ? "link" : webkit_hit_test_result_context_is_editable(hit) ? "text" : "default");
    say("status", page->id, link ? webkit_hit_test_result_get_link_uri(hit) : "");
}

#define ICON_SIDE 64

/* the page's icons changed: the smallest that is sharp enough is told, made smaller when it is huge */
static void icons(WebKitWebView *v, GParamSpec *spec, Page *page)
{
    WebKitImageList *list = webkit_web_view_get_page_icons(v);
    WebKitImage *best = NULL;
    for (gsize i = 0; list && i < webkit_image_list_get_length(list); i++) {
        WebKitImage *image = webkit_image_list_get(list, i);
        int w = webkit_image_get_width(image), has = best ? webkit_image_get_width(best) : 0;
        if (!best || (has < 32 ? w > has : w >= 32 && w < has))
            best = image;
    }
    if (!best)
        return;
    int w = webkit_image_get_width(best), h = webkit_image_get_height(best);
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096)
        return;
    gsize size, stride = webkit_image_get_stride(best);
    const guint8 *pixels = g_bytes_get_data(webkit_image_as_bytes(best), &size);
    if (size < stride * (h - 1) + (gsize)w * 4)
        return;
    int step = (MAX(w, h) + ICON_SIDE - 1) / ICON_SIDE;
    int ow = MAX(w / step, 1), oh = MAX(h / step, 1);
    printf("icon %d %d %d ", page->id, ow, oh);
    for (int y = 0; y < oh; y++) {
        for (int x = 0; x < ow; x++) {
            unsigned sum[4] = {0}, n = 0;
            for (int j = y * step; j < (y + 1) * step && j < h; j++)
                for (int i = x * step; i < (x + 1) * step && i < w; i++, n++)
                    for (int c = 0; c < 4; c++)
                        sum[c] += pixels[j * stride + i * 4 + c];
            for (int c = 0; c < 4; c++)
                printf("%02x", n ? sum[c] / n : 0);
        }
    }
    printf("\n");
    fflush(stdout);
}

/* set while the engine itself fills its clipboard: that is no news to the browser */
static gboolean filling;

static void copied(WPEClipboard *clipboard, GParamSpec *spec, gpointer unused)
{
    if (filling || !shown)
        return;
    gsize size = 0;
    char *text = wpe_clipboard_read_text(clipboard, "text/plain", &size);
    if (text && size) {
        printf("copy %d ", shown->id);
        for (gsize i = 0; i < size; i++) {
            if (text[i] == '\\')
                fputs("\\\\", stdout);
            else if (text[i] == '\n')
                fputs("\\n", stdout);
            else if (text[i] == '\r')
                fputs("\\r", stdout);
            else if (text[i])
                putchar(text[i]);
        }
        putchar('\n');
        fflush(stdout);
    }
    g_free(text);
}

static void fill_clipboard(const char *escaped)
{
    char *text = g_strcompress(escaped);
    WPEClipboardContent *content = wpe_clipboard_content_new();
    wpe_clipboard_content_set_text(content, text);
    filling = TRUE;
    wpe_clipboard_set_content(wpe_display_get_clipboard(display), content);
    filling = FALSE;
    wpe_clipboard_content_unref(content);
    g_free(text);
}

static void opened(int id, int background)
{
    printf("opened %d %d\n", id, background);
    fflush(stdout);
}

/* what wants a new window gets a new tab (WebKit lets this happen only at the user's own click) */
static WebKitWebView *create(WebKitWebView *v, WebKitNavigationAction *action, Page *from)
{
    Page *page = add_page(next_id++, from->web);
    opened(page->id, 0);
    show(page);
    return page->web;
}

/* a link clicked with the middle button, or with Ctrl, opens in a tab behind */
static gboolean decide(WebKitWebView *v, WebKitPolicyDecision *decision, WebKitPolicyDecisionType type, Page *from)
{
    if (type == WEBKIT_POLICY_DECISION_TYPE_RESPONSE)
        return decide_response(decision);
    if (type != WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION)
        return FALSE;
    WebKitNavigationAction *action = webkit_navigation_policy_decision_get_navigation_action(WEBKIT_NAVIGATION_POLICY_DECISION(decision));
    if (webkit_navigation_action_get_navigation_type(action) != WEBKIT_NAVIGATION_TYPE_LINK_CLICKED)
        return FALSE;
    if (webkit_navigation_action_get_mouse_button(action) != 2 && !(webkit_navigation_action_get_modifiers(action) & WPE_MODIFIER_KEYBOARD_CONTROL))
        return FALSE;
    Page *page = add_page(next_id++, NULL);
    /* the tab is told of first: loading says its address at once */
    opened(page->id, 1);
    wpe_view_set_visible(page->view, FALSE);
    webkit_web_view_load_request(page->web, webkit_navigation_action_get_request(action));
    webkit_policy_decision_ignore(decision);
    return TRUE;
}

static void closing(WebKitWebView *v, Page *page)
{
    printf("closed %d\n", page->id);
    fflush(stdout);
}

/* camera, microphone, screen, location and notifications are asked of the browser; the rest is refused */
static gboolean permission(WebKitWebView *v, WebKitPermissionRequest *request, Page *page)
{
    const char *kinds = NULL;
    if (WEBKIT_IS_USER_MEDIA_PERMISSION_REQUEST(request)) {
        WebKitUserMediaPermissionRequest *media = WEBKIT_USER_MEDIA_PERMISSION_REQUEST(request);
        gboolean sound = webkit_user_media_permission_is_for_audio_device(media);
        gboolean picture = webkit_user_media_permission_is_for_video_device(media);
        kinds = webkit_user_media_permission_is_for_display_device(media) ? "screen"
            : sound && picture ? "camera,microphone" : picture ? "camera" : "microphone";
    } else if (WEBKIT_IS_NOTIFICATION_PERMISSION_REQUEST(request)) {
        kinds = "notifications";
    } else if (WEBKIT_IS_GEOLOCATION_PERMISSION_REQUEST(request)) {
        kinds = "location";
    } else if (WEBKIT_IS_DEVICE_INFO_PERMISSION_REQUEST(request) && site_has(page, 'k')) {
        /* the names of cameras and microphones, for a site that may use one */
        webkit_permission_request_allow(request);
        return TRUE;
    }
    if (!kinds) {
        webkit_permission_request_deny(request);
        return TRUE;
    }
    Wanted *one = g_new0(Wanted, 1);
    int n = next_wanted++;
    one->page = page->id;
    one->request = g_object_ref(request);
    g_hash_table_insert(wanted, GINT_TO_POINTER(n), one);
    printf("ask %d %d %s\n", page->id, n, kinds);
    fflush(stdout);
    return TRUE;
}

static void grant(int n, int yes)
{
    Wanted *one = g_hash_table_lookup(wanted, GINT_TO_POINTER(n));
    if (!one)
        return;
    if (yes)
        webkit_permission_request_allow(one->request);
    else
        webkit_permission_request_deny(one->request);
    g_hash_table_remove(wanted, GINT_TO_POINTER(n));
}

/* what a page asked for is refused once it is gone or elsewhere */
static void unask(int page)
{
    GHashTableIter all;
    gpointer value;
    int any = 0;
    g_hash_table_iter_init(&all, wanted);
    while (g_hash_table_iter_next(&all, NULL, &value)) {
        Wanted *one = value;
        if (one->page != page)
            continue;
        webkit_permission_request_deny(one->request);
        g_hash_table_iter_remove(&all);
        any = 1;
    }
    if (any) {
        printf("unask %d\n", page);
        fflush(stdout);
    }
}

static void wanted_free(gpointer data)
{
    Wanted *one = data;
    g_object_unref(one->request);
    g_free(one);
}

static gboolean notification(WebKitWebView *v, WebKitNotification *note, Page *page)
{
    const char *title = webkit_notification_get_title(note);
    const char *body = webkit_notification_get_body(note);
    char *both = g_strdup_printf("%s\t%s", title ? title : "", body ? body : "");
    printf("notify %d ", page->id);
    print_escaped(both);
    g_free(both);
    return TRUE;
}

/* WebKit has no menu of its own here: the browser draws one for what is under the pointer */
static gboolean context(WebKitWebView *v, WebKitContextMenu *menu, WebKitHitTestResult *hit, Page *page)
{
    say("link", page->id, webkit_hit_test_result_context_is_link(hit) ? webkit_hit_test_result_get_link_uri(hit) : "");
    say("image", page->id, webkit_hit_test_result_context_is_image(hit) ? webkit_hit_test_result_get_image_uri(hit) : "");
    printf("menu %d %d\n", page->id, (webkit_hit_test_result_context_is_editable(hit) ? 1 : 0) | (webkit_hit_test_result_context_is_selection(hit) ? 2 : 0));
    fflush(stdout);
    return TRUE;
}

static void found(WebKitFindController *find, guint count, Page *page)
{
    printf("found %d %u\n", page->id, count);
    fflush(stdout);
}

static void not_found(WebKitFindController *find, Page *page)
{
    printf("found %d 0\n", page->id);
    fflush(stdout);
}

/* a page (a video) takes the whole window or gives it back; the browser makes the window so */
static gboolean enter_fullscreen(WebKitWebView *v, Page *page)
{
    /* (the picture-in-picture's own doing: the browser's window has nothing to do with it) */
    if (page == pip) {
        g_object_set_data(G_OBJECT(v), "memrium-pip", GINT_TO_POINTER(1));
        return FALSE;
    }
    printf("fullscreen %d 1\n", page->id);
    fflush(stdout);
    return FALSE;
}

static gboolean leave_fullscreen(WebKitWebView *v, Page *page)
{
    if (g_object_get_data(G_OBJECT(v), "memrium-pip")) {
        g_object_set_data(G_OBJECT(v), "memrium-pip", NULL);
        /* the page left it on its own (went elsewhere, or its player did): the picture is over */
        if (page == pip) {
            pip_leave();
            say("pipend", page->id, "");
        }
        return FALSE;
    }
    printf("fullscreen %d 0\n", page->id);
    fflush(stdout);
    return FALSE;
}

static Page *add_page(int id, WebKitWebView *related)
{
    Page *page = g_new0(Page, 1);
    page->id = id;
    page->content = webkit_user_content_manager_new();
    if (sheet)
        webkit_user_content_manager_add_style_sheet(page->content, sheet);
    page->web = WEBKIT_WEB_VIEW(related
        ? g_object_new(WEBKIT_TYPE_WEB_VIEW, "display", display, "related-view", related, "user-content-manager", page->content, NULL)
        : g_object_new(WEBKIT_TYPE_WEB_VIEW, "display", display, "network-session", session, "user-content-manager", page->content, NULL));
    /* (in the world of passwords.js alone: a page cannot speak through it) */
    webkit_user_content_manager_register_script_message_handler(page->content, "login", "memrium");
    g_signal_connect(page->content, "script-message-received::login", G_CALLBACK(login_said), page);
    /* (the view keeps it) */
    g_object_unref(page->content);
    refill(page);
    page->view = webkit_web_view_get_wpe_view(page->web);
    if (!page->view) {
        fprintf(stderr, "engine: the page has no view\n");
        exit(1);
    }
    g_hash_table_insert(pages, GINT_TO_POINTER(id), page);
    equip(page);
    /* a text file or an old page that names no encoding is nearly always this one today */
    webkit_settings_set_default_charset(webkit_web_view_get_settings(page->web), "UTF-8");
    enable_storage_features(webkit_web_view_get_settings(page->web));
    take_over_views(page->view);
    g_signal_connect(page->view, "buffer-rendered", G_CALLBACK(rendered), page);
    g_signal_connect(page->web, "notify", G_CALLBACK(changed), page);
    g_signal_connect(page->web, "notify::page-icons", G_CALLBACK(icons), page);
    g_signal_connect(page->web, "mouse-target-changed", G_CALLBACK(target), page);
    g_signal_connect(page->web, "create", G_CALLBACK(create), page);
    g_signal_connect(page->web, "decide-policy", G_CALLBACK(decide), page);
    g_signal_connect(page->web, "close", G_CALLBACK(closing), page);
    g_signal_connect(page->web, "web-process-terminated", G_CALLBACK(crashed), page);
    g_signal_connect(page->web, "permission-request", G_CALLBACK(permission), page);
    g_signal_connect(page->web, "show-notification", G_CALLBACK(notification), page);
    /* (off in WebKit unless asked for: without it a page finds no camera at all) */
    webkit_settings_set_enable_media_stream(webkit_web_view_get_settings(page->web), TRUE);
    webkit_settings_set_enable_webrtc(webkit_web_view_get_settings(page->web), TRUE);
    g_signal_connect(page->web, "script-dialog", G_CALLBACK(script_dialog), page);
    g_signal_connect(page->web, "run-file-chooser", G_CALLBACK(choose), page);
    g_signal_connect(page->web, "load-changed", G_CALLBACK(load_changed), page);
    g_signal_connect(page->web, "context-menu", G_CALLBACK(context), page);
    g_signal_connect(page->web, "enter-fullscreen", G_CALLBACK(enter_fullscreen), page);
    g_signal_connect(page->web, "leave-fullscreen", G_CALLBACK(leave_fullscreen), page);
    g_signal_connect(webkit_web_view_get_find_controller(page->web), "found-text", G_CALLBACK(found), page);
    g_signal_connect(webkit_web_view_get_find_controller(page->web), "failed-to-find-text", G_CALLBACK(not_found), page);
    return page;
}

#include "memory.h"

int main(int argc, char **argv)
{
    if (argc != 4) {
        fprintf(stderr, "usage: %s FRAMES_FILE DATA_DIR CACHE_DIR\n", argv[0]);
        return 2;
    }
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    frames_fd = open(argv[1], O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (frames_fd < 0 || ftruncate(frames_fd, 2 * (off_t)SLOT_BYTES)) {
        perror("engine: frames file");
        return 1;
    }
    display = wpe_display_headless_new();
    GError *error = NULL;
    if (!wpe_display_connect(display, &error)) {
        fprintf(stderr, "engine: no display: %s\n", error->message);
        return 1;
    }
    /* the browser's window has these; without being told, pages think there is no mouse */
    wpe_display_set_available_input_devices(display, WPE_AVAILABLE_INPUT_DEVICE_MOUSE | WPE_AVAILABLE_INPUT_DEVICE_KEYBOARD);
    char *pip_file = g_strconcat(argv[1], ".pip", NULL);
    pip_fd = open(pip_file, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    g_free(pip_file);
    snap_file = g_strconcat(argv[1], ".snap", NULL);
    session = webkit_network_session_new(argv[2], argv[3]);
    g_signal_connect(webkit_web_context_get_default(), "initialize-notification-permissions", G_CALLBACK(notification_permissions), NULL);
    char *cookies = g_build_filename(argv[2], "cookies.sqlite", NULL);
    webkit_cookie_manager_set_persistent_storage(webkit_network_session_get_cookie_manager(session), cookies, WEBKIT_COOKIE_PERSISTENT_STORAGE_SQLITE);
    webkit_website_data_manager_set_favicons_enabled(webkit_network_session_get_website_data_manager(session), TRUE);
    g_signal_connect(wpe_display_get_clipboard(display), "notify::change-count", G_CALLBACK(copied), NULL);
    held = g_hash_table_new_full(NULL, NULL, NULL, g_object_unref);
    const char *socket_number = g_getenv("MEMRIUM_WEB_BUFFERS");
    if (socket_number) {
        buffers_fd = atoi(socket_number);
        /* (WebKit's own processes need not have it) */
        fcntl(buffers_fd, F_SETFD, FD_CLOEXEC);
        g_unsetenv("MEMRIUM_WEB_BUFFERS");
    }
    asked = g_hash_table_new_full(NULL, NULL, NULL, g_free);
    wanted = g_hash_table_new_full(NULL, NULL, NULL, wanted_free);
    downloads = g_hash_table_new_full(NULL, NULL, NULL, g_object_unref);
    taken = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_signal_connect(session, "download-started", G_CALLBACK(download_started), NULL);
    rules = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)webkit_user_content_filter_unref);
    char *compiled = g_build_filename(argv[2], "filters-compiled", NULL);
    store = webkit_user_content_filter_store_new(compiled);
    g_free(compiled);
    /* (in a world of its own: the page's scripts see none of it) */
    passwords = webkit_user_script_new_for_world(passwords_js, WEBKIT_USER_CONTENT_INJECT_TOP_FRAME, WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_END, "memrium", NULL, NULL);
    selection = webkit_user_script_new_for_world(selection_js, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES, WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_END, "memrium", NULL, NULL);
    pages = g_hash_table_new_full(NULL, NULL, NULL, g_free);

    watch_memory();
    checks = g_hash_table_new_full(NULL, NULL, NULL, check_free);
    loop = g_main_loop_new(NULL, FALSE);
    GIOChannel *channel = g_io_channel_unix_new(STDIN_FILENO);
    g_io_channel_set_flags(channel, G_IO_FLAG_NONBLOCK, NULL);
    g_io_add_watch(channel, G_IO_IN | G_IO_HUP | G_IO_ERR, input, NULL);
    g_main_loop_run(loop);
    return 0;
}
