# Install VMIA

Choose your host on the [download index](https://wisp.me/downloads/) or [GitHub Releases](https://github.com/beordle/vmia/releases). Download the archive and `SHA256SUMS.txt` from the **same version**. These instructions use trusted Linux programs and images. Read the [security model](../SECURITY.md) before mounting files or running other workloads.

## Windows x64 preview

Open PowerShell in the download folder. Compare the two hashes below, ignoring letter case. Stop if the archive is missing from the list or the hashes differ.

```powershell
Select-String -Path .\SHA256SUMS.txt -Pattern '  vmia-windows-x86_64\.zip$'
(Get-FileHash .\vmia-windows-x86_64.zip -Algorithm SHA256).Hash
```

Extract the entire ZIP to a new directory. Open PowerShell in the folder containing `vmia.exe`.

```powershell
.\vmia.exe --version
.\vmia.exe shell -- cat /etc/alpine-release
.\vmia.exe shell
```

Double-clicking `vmia.exe` also opens the shell. Use PowerShell to see any startup errors. Windows keeps the default environment under `%LOCALAPPDATA%\VMIA`. See [terminal shortcuts and directory sharing](cookbook.md#windows-x64-with-the-default-appcontainer).

## Linux x86-64

Run these commands in the download folder. The first command must print `OK` before you extract the archive into a fresh directory.

```sh
grep '  vmia-linux-x86_64\.tar\.gz$' SHA256SUMS.txt | sha256sum -c - &&
    tar -xzf vmia-linux-x86_64.tar.gz &&
    cd vmia-linux-x86_64
```

## Apple Silicon macOS

Use Terminal in the download folder. Check for `OK` and keep the extracted worker bundle and libraries beside the executable.

```sh
grep '  vmia-macos-arm64\.tar\.gz$' SHA256SUMS.txt | shasum -a 256 -c - &&
    tar -xzf vmia-macos-arm64.tar.gz &&
    cd vmia-macos-arm64
```

## First run on Linux or macOS

```sh
./vmia --version
./vmia shell -- cat /etc/alpine-release
./vmia shell
```

## Check the guest on any host

On a new installation, the first shell command downloads and verifies Alpine and prints `3.21.3`. The next command opens a Linux prompt. Try the following commands **inside Linux**.

```sh
uname -m
pwd
top
```

Press `q` to leave Top. Run `exit` to return to the host. Files in `/root` and packages installed with `apk` persist across shell sessions. To start a separate environment, set `VMIA_HOME` in your host terminal to a new writable directory before launching VMIA. Keep the previous directory until you have backed up any work you need.

## Offline setup and troubleshooting

- **No download access** — Before the first shell launch, obtain and verify a trusted Alpine minirootfs archive on a connected machine. Use x86_64 for the Windows and Linux packages above or aarch64 for Apple Silicon. Transfer the archive and run `./vmia import ./alpine.tar.gz` or `.\vmia.exe import .\alpine.tar.gz` from the extracted folder. Then repeat the version check. Installing additional packages requires access to a package repository.
- **Download or integrity error** — Check the network, system clock and available disk space. Retry from a terminal. If verification still fails, stop and obtain a verified copy.
- **Missing worker or executable** — Check the host architecture and extract the complete archive again. If the operating system blocks the program, follow your organization's software approval process.
- **Building from a checkout** — Use the [build recipes](cookbook.md#1-build-for-every-host). The default output is under the directory passed to the build script.

Next, try [checkpoint and resume](../README.md#2-checkpoint-and-resume-a-live-counter). See [release support](../RELEASE_SUPPORT.md) for other architectures and experimental builds.
