#define WIN32_LEAN_AND_MEAN
#include <stdio.h>
#include <windows.h>

int main(void)
{
    if (!CreateDirectoryW(L"Z:\\root\\unicode-probe", NULL)) {
        fprintf(stderr, "CreateDirectoryW failed with %lu\n", (unsigned long)GetLastError());
        return 1;
    }

    HANDLE file = CreateFileW(L"Z:\\root\\unicode-probe/\u4e2d\u6587.txt", GENERIC_WRITE,
                              FILE_SHARE_READ, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "CreateFileW failed with %lu\n", (unsigned long)GetLastError());
        return 2;
    }

    static const char contents[] = "UTF-8 locale file probe\n";
    DWORD written;
    BOOL ok = WriteFile(file, contents, sizeof(contents) - 1, &written, NULL);
    CloseHandle(file);
    if (!ok || written != sizeof(contents) - 1) return 3;

    puts("win32 wow64 Unicode file ok");
    return 0;
}
