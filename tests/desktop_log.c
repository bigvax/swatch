// Exercise the actual tray launcher with a child that emits KDE diagnostics.
// Run with a temporary XDG_STATE_HOME and the project log path as argv[1].
#include "../src/tray.c"
#include <assert.h>

int main(int argc, char **argv)
{
    assert(argc == 2 && getenv("XDG_STATE_HOME"));
    struct tray tray = {.context = g_main_context_new(), .history_path = argv[1]};
    char *args[] = {"sh", "-c", "echo 'kf.i18n: Trying to convert empty KLocalizedString to QString.' >&2", NULL};
    for (int i = 0; i < 5; ++i) {
        launch_application(&tray, args, OPEN_VIEWER);
        while (!g_main_context_iteration(tray.context, TRUE)) { }
    }
    g_main_context_unref(tray.context);
    g_autofree char *diag = g_build_filename(g_get_user_state_dir(), "swatch", "desktop.log", NULL);
    g_autofree char *data = NULL;
    assert(g_file_get_contents(diag, &data, NULL, NULL));
    g_auto(GStrv) lines = g_strsplit(data, "\n", -1);
    assert(g_strv_length(lines) == 6);
    assert(!g_file_test(argv[1], G_FILE_TEST_EXISTS));
    return 0;
}
