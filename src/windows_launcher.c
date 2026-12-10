/* Keep Win32 imports only: this launcher finds the portable runtime beside it. */
#include <windows.h>
#include <stdio.h>
#include <wchar.h>

static int launch_error(DWORD error)
{
#if SWATCH_TRAY
    wchar_t message[160];
    _snwprintf(message, sizeof message / sizeof *message,
               L"Не удалось запустить Swatch из папки runtime. Ошибка Windows: %lu.", (unsigned long)error);
    MessageBoxW(NULL, message, L"Swatch", MB_OK | MB_ICONERROR);
#else
    fprintf(stderr, "Could not start Swatch from the runtime directory (Windows error %lu).\n",
            (unsigned long)error);
#endif
    return 1;
}

int main(void)
{
#if SWATCH_TRAY
    const wchar_t program[] = L"runtime\\Swatch-Tray.exe";
#else
    const wchar_t program[] = L"runtime\\swatch.exe";
#endif
    wchar_t path[32768];
    DWORD length = GetModuleFileNameW(NULL, path, sizeof path / sizeof *path);
    if (!length || length >= sizeof path / sizeof *path)
        return launch_error(GetLastError());
    wchar_t *directory = wcsrchr(path, L'\\');
    if (!directory || (size_t)(directory + 1 - path) + sizeof program / sizeof *program > sizeof path / sizeof *path)
        return launch_error(ERROR_BUFFER_OVERFLOW);
    wcscpy(directory + 1, program);

    /* Replace only argv[0]. Forward the PowerShell/cmd quoting of all arguments intact. */
    const wchar_t *tail = GetCommandLineW();
    while (*tail == L' ' || *tail == L'\t')
        tail++;
    if (*tail == L'"') {
        tail++;
        while (*tail && *tail != L'"')
            tail++;
        if (*tail)
            tail++;
    } else {
        while (*tail && *tail != L' ' && *tail != L'\t')
            tail++;
    }
    wchar_t command[32768];
    if (wcslen(path) + wcslen(tail) + 3 > sizeof command / sizeof *command)
        return launch_error(ERROR_BUFFER_OVERFLOW);
    wcscpy(command, L"\"");
    wcscat(command, path);
    wcscat(command, L"\"");
    wcscat(command, tail);

    STARTUPINFOW startup = {.cb = sizeof startup};
    PROCESS_INFORMATION child;
#if !SWATCH_TRAY
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
#endif
    if (!CreateProcessW(path, command, NULL, NULL, !SWATCH_TRAY, 0, NULL, NULL, &startup, &child))
        return launch_error(GetLastError());
    CloseHandle(child.hThread);

    DWORD result = 0;
#if !SWATCH_TRAY
    if (WaitForSingleObject(child.hProcess, INFINITE) != WAIT_OBJECT_0 || !GetExitCodeProcess(child.hProcess, &result))
        result = 1;
#endif
    CloseHandle(child.hProcess);
    return (int)result;
}
