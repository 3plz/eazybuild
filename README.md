## Eazybuild
Just a low-weight builder built with C and inspired by the Zig compiler. You can read the guide in [GUIDE.md](GUIDE.md).

## Build & Install
For first-time installation:
```bash
git clone https://github.com/3plz/eazybuild.git
cd eazybuild
cc -std=c11 -O2 -Isrc src/cli/main.c src/core/util.c src/core/process.c -o eazybuild
./eazybuild --release install && rm ./eazybuild
```

After the first install, rebuild and reinstall from the repo directory:
```bash
eazybuild --release install
```

## Windows (MSYS2)

Use the **MSYS** shell in [MSYS2](https://www.msys2.org/) and install the MSYS
compiler and build tools with `pacman -S gcc base-devel`. Then run:

```bash
cc -std=c11 -O2 -Isrc src/cli/main.c src/core/util.c src/core/process.c -o eazybuild.exe
./eazybuild.exe --release install
rm ./eazybuild.exe
```

The installed program requires the MSYS2 runtime; native MinGW, MSVC and
PowerShell builds are not currently supported.
