typedef void *Handle;
typedef unsigned long Dword;
__declspec(dllimport) Handle __stdcall GetStdHandle(Dword);
__declspec(dllimport) int __stdcall WriteFile(Handle, const void *, Dword, Dword *, void *);
__declspec(dllimport) __attribute__((noreturn)) void __stdcall ExitProcess(unsigned int);
void start(void)
{
    static const char message[] = "win32 wow64 ok\r\n";
    Dword written = 0;
    int ok = WriteFile(GetStdHandle((Dword)-11), message, sizeof(message) - 1, &written, 0);
    ExitProcess(ok && written == sizeof(message) - 1 ? 0 : 1);
}
