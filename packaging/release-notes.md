## Download

Pick the file for your system:

| You use | Download | Install |
| --- | --- | --- |
| Debian, Ubuntu, Pop!_OS, Mint | `feather-fm_@VERSION@_amd64.deb` | `sudo apt install ./feather-fm_@VERSION@_amd64.deb` |
| Fedora, openSUSE, RHEL | `feather-fm-@VERSION@-1.x86_64.rpm` | `sudo dnf install ./feather-fm-@VERSION@-1.x86_64.rpm` (openSUSE: `sudo zypper install`) |
| Arch, Manjaro, EndeavourOS | `feather-fm-@VERSION@-1-x86_64.pkg.tar.zst` | `sudo pacman -U feather-fm-@VERSION@-1-x86_64.pkg.tar.zst` |
| Any distribution, nothing to install | `feather-fm-@VERSION@-x86_64.AppImage` | `chmod +x feather-fm-@VERSION@-x86_64.AppImage`, then run it |
| Any distribution, without root | `feather-fm-@VERSION@-linux-x86_64.tar.gz` | Unpack it and run `./install.sh` (installs to `~/.local`; `./install.sh --uninstall` removes it) |

All packages are for 64-bit x86 and need glibc 2.35 or newer (Ubuntu 22.04, Debian 12, Fedora 36 and later).
For network places, trash and mounts, install `gvfs` (Debian and Ubuntu: `gvfs-backends`).
