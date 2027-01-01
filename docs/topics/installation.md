---
title: "Installation"
description: >
  Install Valkey on Linux, macOS, and Windows
---

This page shows how to install Valkey, run it, and connect to it. For advice on running Valkey in production, see [Valkey Administration](admin.md).

## Install Valkey

Choose one of the following methods. If you're trying Valkey for the first time, use your Linux package manager (also on Windows with WSL), Homebrew on macOS, or Docker.

- [Install Valkey from source](#install-valkey-from-source)
- [Install Valkey using Docker](#install-valkey-using-docker)
- [Install Valkey on macOS](#install-valkey-on-macos)
- [Install Valkey using Linux and BSD package managers](#install-valkey-using-linux-and-bsd-package-managers)
- [Install Valkey on Windows](#install-valkey-on-windows)

To run Valkey as a service that starts on boot, see [Install Valkey as a system service](#install-valkey-as-a-system-service).

### Install Valkey from source

Download a source tarball from the [GitHub Releases](https://github.com/valkey-io/valkey/releases) page. Unpack it, replacing `9.2.1` with the version you downloaded (e.g. `tar -xzvf valkey-9.2.1.tar.gz`), and follow the instructions in the included `README.md`.

### Install Valkey using Docker

Start a container and publish the default port on the host's loopback interface:

```bash
docker run --name valkey -p 127.0.0.1:6379:6379 -d valkey/valkey
```

**Note:** The `valkey/valkey` image turns off protected mode and sets no password. Publishing the port on all interfaces (`-p 6379:6379`) makes the instance reachable from other machines without authentication. Set up authentication first; see [Securing Valkey](#securing-valkey).

The image stores its data in `/data`. To keep your data when you remove or replace the container, use this command instead of the one above. It mounts a named volume at `/data`:

```bash
docker run --name valkey -p 127.0.0.1:6379:6379 -v valkey-data:/data -d valkey/valkey
```

The volume keeps only what Valkey has saved to disk, so changes made after the last snapshot are lost if Valkey doesn't save on shutdown. Stop the container with `docker stop` before you remove it; `docker rm -f` kills Valkey without saving. By default `docker stop` kills the container after 10 seconds, so if saving takes longer, give it more time with `docker stop -t <seconds> valkey`. See [Persistence](persistence.md).

To use `valkey-cli` without installing it on the host, run it inside the container:

```bash
docker exec -it valkey valkey-cli
```

[Valkey's Docker Hub page](https://hub.docker.com/r/valkey/valkey) lists the image tags and configuration options.

### Install Valkey on macOS

You can install Valkey on macOS using [Homebrew](https://brew.sh/):

```bash
brew install valkey
# To run Valkey as a service, use
brew services start valkey
# Check that it's running using
brew services info valkey
# and stop it using
brew services stop valkey
```

Or by using [MacPorts](https://www.macports.org/):

```bash
sudo port install valkey
```

### Install Valkey using Linux and BSD package managers

The following package managers are known to provide Valkey. The list is incomplete and may be out of date; if you find a problem, please submit a PR to update it.

You can use [pkgs.org](https://pkgs.org/download/valkey) (Linux and Unix only) or [repology.org](https://repology.org/project/valkey/versions) to check which Valkey versions your distribution provides.

#### apt (Debian based)

Valkey is available on these Debian-based distributions: Debian, Ubuntu (24.04 and later), Mint, Devuan, Raspbian, PureOS and Kali Linux.

```bash
sudo apt update
# valkey-server installs the server; valkey-tools installs valkey-cli and valkey-benchmark
sudo apt install valkey-server valkey-tools
# For symlinked binaries to redis-cli and other redis-* tools (Ubuntu 24.04 only)
sudo apt install valkey-redis-compat
```

`valkey-server` also provides the name `valkey`, so `sudo apt install valkey` installs the same packages.

On Debian 12 (bookworm), Valkey is only available from the `bookworm-backports` repository, which stopped receiving updates on August 9, 2026. Prefer Debian 13 (trixie) or another installation method. To use backports anyway, [enable them](https://backports.debian.org/Instructions/) and install it with:

```bash
sudo apt install -t bookworm-backports valkey-server valkey-tools
```

#### apk (Alpine Linux/Wolfi)

```bash
sudo apk update
sudo apk add valkey
# Below relevant for Alpine.
# For valkey-cli
sudo apk add valkey-cli
# For symlinked binaries to redis-cli and redis-server
sudo apk add valkey-compat
```

#### yum (CentOS/RHEL/Fedora)

```bash
sudo yum install valkey
# For symlinked binaries to redis-cli and redis-server (Fedora only)
sudo yum install valkey-compat-redis
# For valkey-doc (Fedora only; can be used with man, e.g. `man hgetall`, `man valkey.conf`, etc.)
sudo yum install valkey-doc
```

**Note:** On RHEL 9.7 and later, RHEL 10, and compatible distributions, such as Rocky Linux, Valkey is in the default AppStream repository. If your version doesn't have Valkey in its default repositories, you can use the [EPEL repository](https://fedoraproject.org/wiki/EPEL) to install it.

#### dnf (Fedora)

```bash
sudo dnf install valkey
# For symlinked binaries to redis-cli and redis-server
sudo dnf install valkey-compat-redis
# For valkey-doc (can be used with man, e.g. `man hgetall`, `man valkey.conf`, etc.)
sudo dnf install valkey-doc
```

#### Other distributions

```bash
# ALT Linux
sudo apt-get install valkey
# Arch Linux/Manjaro
sudo pacman -Syu valkey
# FreeBSD
sudo pkg install valkey
# NixOS
nix-env -i valkey
# openSUSE
sudo zypper install valkey
# Solus
sudo eopkg install valkey
# Void Linux
sudo xbps-install -Su valkey
# Exherbo
cave resolve -x dev-db/valkey
```

#### Miscellaneous

Valkey is also available from [SlackBuilds](https://slackbuilds.org/repository/15.0/system/valkey/)
and [OpenPKG](https://openpkg.com/).

### Install Valkey on Windows

Valkey doesn't officially support Windows, but for development you can run it
in [WSL](https://learn.microsoft.com/windows/wsl/install) (Windows Subsystem for Linux).
Once WSL is set up, follow the Linux instructions above for your WSL distribution's
package manager (for example, `apt` for the default Ubuntu distribution).

## Recommended Linux settings

Apply these settings on Linux hosts (including WSL) that run Valkey, whichever installation method you used. For containers, apply them on the host.

* Set the Linux kernel overcommit memory setting to 1, so that background saves don't fail. Apply it now and keep it after a reboot:

  ```bash
  sudo sysctl vm.overcommit_memory=1
  echo 'vm.overcommit_memory = 1' | sudo tee /etc/sysctl.d/99-valkey.conf
  ```

  Use a file in `/etc/sysctl.d/` rather than `/etc/sysctl.conf`, which some distributions, such as Debian 13, no longer read. See [FAQ: Background saving fails with a fork() error on Linux?](faq.md#background-saving-fails-with-a-fork-error-on-linux) for details.

* Transparent Huge Pages (THP) can increase Valkey's memory usage and latency. Valkey turns THP off for its own process by default (the `disable-thp` option), so you don't need to change the system-wide setting. If Valkey can't do this, it logs a warning at startup; in that case, see [Latency Diagnosis - Latency induced by transparent huge pages](latency.md#latency-induced-by-transparent-huge-pages).

## Test if you can connect to Valkey by using the CLI

Programs talk to Valkey over a TCP socket using a Valkey-specific protocol, which the client libraries for each programming language implement. Valkey also includes a command-line tool, [valkey-cli](cli.md), that sends commands to Valkey.

If you installed Valkey with a Linux package manager, it may already be running as a service; see [Manage the Valkey service](#manage-the-valkey-service). Otherwise, you can run Valkey in the foreground in a separate terminal using `valkey-server` and stop it by pressing `Ctrl-C`. Without a configuration file, it listens on all network interfaces and saves its data in the current directory, so use this only for a quick test.

To check that Valkey is running, use:

```bash
valkey-cli ping
```

Valkey replies with `PONG`. By default, `valkey-cli` connects to the Valkey instance on localhost port 6379. To connect to a different host or port, see the [valkey-cli documentation](cli.md).

Run `valkey-cli` without arguments to start it in interactive mode:

```
$ valkey-cli
127.0.0.1:6379> ping
PONG
```

## Securing Valkey

By default Valkey has no authentication. The `valkey.conf` file shipped with Valkey and with the distribution packages listens only on the loopback interface, and protected mode refuses connections from other hosts while no password is set. However, if you start Valkey without a configuration file, it listens on all interfaces, and some setups, such as the official Docker image, turn protected mode off. Don't expose Valkey to the internet without securing it first:

1. Make sure the port Valkey uses to listen for connections (by default 6379 and additionally 16379 if you run Valkey in cluster mode, plus 26379 for Sentinel) is firewalled, so that it is not possible to contact Valkey from the outside world.
2. Use a configuration file where the `bind` directive is set, so that Valkey listens only on the network interfaces you use. For example, only the loopback interface (127.0.0.1) if you are accessing Valkey locally from the same computer.
3. Set up authentication using [Access Control List (ACL)](acl.md) or the `requirepass` option, so that clients must authenticate with the `AUTH` command.
4. Use [TLS](tls.md) to encrypt traffic between Valkey servers and Valkey clients if your environment requires encryption.

At a minimum, set up the firewall. Then try to connect with `valkey-cli` from an external host to confirm that the instance is not reachable.

For more information, see [Security](security.md) and the [Quick start](quickstart.md).

## Use Valkey from your application

To use Valkey from your application, install a Valkey client library for your programming language. See the [full list of clients](https://valkey.io/clients/).

## Valkey persistence

With the default configuration, Valkey saves a snapshot of the dataset to disk only from time to time, for example after five minutes if there have been at least 100 changes. If Valkey stops unexpectedly, any changes made after the last snapshot are lost.

To force a snapshot at any time, use the [`BGSAVE`](../commands/bgsave.md) command, which saves in the background, or the [SAVE](../commands/save.md) command, which blocks the server until the snapshot is complete. For stronger durability, enable append-only file (AOF) persistence.

To stop a Valkey server that you started yourself, use the [SHUTDOWN](../commands/shutdown.md) command:

```bash
valkey-cli shutdown
```

With the default settings, which enable RDB snapshots, Valkey saves a snapshot before quitting. If you have enabled AOF, it also flushes the AOF file. If Valkey runs as a service, stop it with the service manager instead (for example, `sudo systemctl stop valkey-server`), because the service may restart Valkey after a `SHUTDOWN`.

For details, see [Persistence](persistence.md).

## Install Valkey as a system service

Running Valkey from the command line is fine for development. On a server, run Valkey as a system service so that it starts again after a reboot.
The Linux distribution packages already include a service.

### Manage the Valkey service

On Linux distributions that use systemd, the packages install a service and a configuration file at `/etc/valkey/valkey.conf`. The service name depends on the distribution:

* Debian and Ubuntu: `valkey-server`. The service starts automatically after installation.
* Fedora, RHEL and compatible distributions: `valkey`. The service is not started after installation.

Use `systemctl` with the service name for your distribution. For example, on Fedora:

```bash
# Start Valkey now and at every boot
sudo systemctl enable --now valkey
# Check that it's running
systemctl status valkey
# Stop it
sudo systemctl stop valkey
```

After you edit `/etc/valkey/valkey.conf`, restart the service: `sudo systemctl restart valkey-server` on Debian and Ubuntu, or `sudo systemctl restart valkey` on Fedora and RHEL.

On Alpine Linux, which uses OpenRC, the `valkey` package provides a service. Enable and start it with:

```bash
sudo apk add valkey valkey-openrc
sudo rc-update add valkey default
sudo rc-service valkey start
```

### Set up a service for a source build

If you build Valkey from source and use systemd, the Valkey source includes example unit files in the `utils` directory: `systemd-valkey_server.service` and `systemd-valkey_multiple_servers@.service`. These examples run Valkey as `root` unless you enable the `User=` and `Group=` lines, which are commented out.

The rest of this section shows how to set up Valkey with the SysV init script included in the Valkey source, for distributions that use SysV init, such as Devuan or Debian without systemd.

**Note:** This init script runs Valkey as the `root` user. For production, prefer your distribution's package, which runs Valkey as an unprivileged `valkey` user. See [Security](security.md). The script's `stop` command also doesn't send a password, so if you set one, it can't stop the server.

If you haven't run `sudo make install` after building Valkey, do so now. By default, `make install` copies the `valkey-server` and `valkey-cli` binaries to `/usr/local/bin`.

1. Create a directory in which to store your Valkey config files and data:

   ```bash
   sudo mkdir /etc/valkey
   sudo mkdir /var/valkey
   ```

2. Copy the init script from the `utils` directory of the Valkey source into `/etc/init.d`. We suggest naming it after the port this instance uses. Then make it executable:

   ```bash
   sudo cp utils/valkey_init_script /etc/init.d/valkey_6379
   sudo chmod 0755 /etc/init.d/valkey_6379
   ```

3. Edit the init script:

   ```bash
   sudo vi /etc/init.d/valkey_6379
   ```

   Set the `VALKEYPORT` variable to the port you are using.
   The pid file path and the configuration file name both depend on it.

4. Copy the template configuration file from the root directory of the Valkey source into `/etc/valkey/`, named after the port:

   ```bash
   sudo cp valkey.conf /etc/valkey/6379.conf
   ```

5. Create a directory inside `/var/valkey` to use as the data and working directory for this instance:

   ```bash
   sudo mkdir /var/valkey/6379
   ```

6. Make these changes in the configuration file:

   * Set `daemonize` to `yes` (the default is `no`).
   * Set `pidfile` to `/var/run/valkey_6379.pid`, changing the port if needed.
   * Set `port` to your port. In this example the default, `6379`, already fits.
   * Set `loglevel` to the level you want.
   * Set `logfile` to `/var/log/valkey_6379.log`.
   * Set `dir` to `/var/valkey/6379`. Don't skip this one.

7. Add the init script to the default runlevels:

   ```bash
   sudo update-rc.d valkey_6379 defaults
   ```

Start the instance:

```bash
sudo /etc/init.d/valkey_6379 start
```

Then check that it works:

1. Run `PING` in a `valkey-cli` session.
2. Run `valkey-cli save` and check that Valkey writes a dump file to `/var/valkey/6379/dump.rdb`.
3. Check that Valkey writes its log to `/var/log/valkey_6379.log`.
4. If you can safely reboot the machine, check that everything still works after a reboot.

## Further configuring Valkey

This page covers only a few of Valkey's configuration parameters. The example [valkey.conf](https://github.com/valkey-io/valkey/blob/unstable/valkey.conf) file explains each option in comments. See also the [configuration article](valkey.conf.md), and the [Administration](admin.md) topic for production advice.

To report a problem with this page or suggest an improvement, open an issue in the [valkey repository](https://github.com/valkey-io/valkey/issues).
