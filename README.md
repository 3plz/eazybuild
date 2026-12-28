## Eazybuild
Just a low-weight builder built with C and inspired by the Zig compiler. You can read the guide in [GUIDE.md](GUIDE.md).

## Build & Install
On macOS, install the Xcode Command Line Tools (`xcode-select --install`) first.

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
