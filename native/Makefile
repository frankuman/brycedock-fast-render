CC = i686-w64-mingw32-gcc
CFLAGS = -O2 -Wall -Wextra -Wno-unused-parameter
all: brycehook.dll brycerender.exe
brycehook.dll: hook.c
	$(CC) $(CFLAGS) -shared -o $@ $< -static-libgcc -Wl,--enable-stdcall-fixup -lws2_32
brycerender.exe: launcher.c
	$(CC) $(CFLAGS) -o $@ $< -static-libgcc
clean:
	rm -f brycehook.dll brycerender.exe
