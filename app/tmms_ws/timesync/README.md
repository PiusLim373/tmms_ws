# pc5 time sync

Keeps pc5's clock (Jetson Orin NX, runs `tmms_run`) correct at boot by syncing it from pc1 (192.168.123.161, Unitree's locked-down PC).

If pc5's clock is wrong, ROS message stamps, TF lookups, logs, rosbag names and TLS certificates all break. pc5's clock was found at **1 Jan 1970** on 2026-12-08, after a software update.

## The problem

Three separate faults combined:

1. **pc5 has no working battery-backed clock.**
   - pc5 has two hardware clocks:
     - `rtc0` is in the power chip (`nvvrs-pseq-rtc`). It is the only one that can have a backup battery.
     - `rtc1` is the SoC's internal clock (`tegra_rtc`). It can't have a backup battery.
   - On pc5, `rtc0` restarts from zero at every power-on, so its coin cell is missing, dead, or not wired on Unitree's carrier board. NVIDIA's own dev kits don't ship with one.
   - Nothing writes the correct time back to `rtc0` either. chrony's `rtcsync` makes the kernel write to `rtc1`.

2. **`/etc/rc.local` runs `hwclock -s`.** It loads the system time from `rtc0`, so every boot resets the clock to 1970. It runs about 1 s after chrony starts, so it can also undo a sync chrony has just made. The file appears to have been rewritten by the software update. It also runs `busybox devmem ...`, which fails because busybox isn't installed.

3. **pc1 reports itself as not synchronised.** pc1 runs chrony as an NTP server, but its replies say leap=3 and stratum 0, meaning it has never synced since boot. NTP clients, including pc5's chrony, reject servers like that.
   - pc1 only becomes synchronised when it can reach the internet.
   - It has no `local stratum 10` fallback, the config line that would let it serve its own clock as valid.
   - pc1's clock itself is accurate. Only the flag is wrong.
   - You can't change pc1's config without Unitree's access.

The result: pc5 boots at 1970 and chrony can't correct it, because pc1 is rejected.

### Boot sequence on pc5 before the fix

| Time after boot | Event | System clock |
|---|---|---|
| ~4 s | Kernel loads the time from `rtc1` | 1970 |
| ~10 s | systemd moves the clock forward to its build date | Jun 2024 |
| ~15 s | chrony starts | |
| ~16 s | `rc.local` runs `hwclock -s` from `rtc0` | 1970 |
| ~16 s | supervisor starts `tmms_ws` / `tmms_ui` | 1970 |

## The fix

| File | Installed to | Purpose |
|---|---|---|
| `tmms_time_sync.py` | `/usr/local/bin/` | Boot-time sync, run once |
| `tmms-time-sync.service` | `/etc/systemd/system/` | Runs it after chrony and rc.local, before supervisor and docker |
| `supervisor-wait-time.conf` | `/etc/systemd/system/supervisor.service.d/10-wait-time.conf` | Makes supervisor (and so the whole stack) wait for the sync |
| `pc1_time_bridge.py`, `pc1-time-bridge.service` | `/usr/local/bin/`, `/etc/systemd/system/` | Optional, see Option B |
| `pc1_time_check.py` | n/a | Diagnostic tool, run by hand |
| `install.sh` | n/a | Installs or uninstalls everything above |

The files live in system locations so OS or Unitree updates don't overwrite them. `rc.local` was avoided for this reason.

### What `tmms_time_sync.py` does

1. Waits up to 90 s for pc1 to answer NTP requests, since pc1 may still be booting.
2. **If pc1 is synchronised** (it has internet), lets chrony do the work with `chronyc waitsync`. If chrony doesn't converge, forces a jump with `chronyc makestep`.
3. **If pc1 is not synchronised,** reads pc1's time directly, ignoring the flag, and sets the clock to it.
4. Always exits 0, so boot is never blocked for more than about 2 minutes.

### Boot sequence after the fix

```
chrony starts → rc.local (hwclock -s disabled) → tmms-time-sync.service → time-sync.target
              → docker (restarts unless-stopped containers: tmms_ui, tmms_c2, tmms_c2_mongo)
              → supervisor → tmms_ws (tmms_run) / tmms_ui / tmms_lichtblick
```

docker is ordered after the sync too. Before that change, containers with `restart: unless-stopped` were started by dockerd about 2 s before the sync finished. They then showed "Up 2 years" in `docker ps`, because their start time was recorded at systemd's build date (Jun 2024). `tmms_run` has no restart policy, so only supervisor starts it.

Once `hwclock -s` is disabled, pc5 boots at systemd's build date (Jun 2024) rather than 1970. The boot sync then corrects it by about 2.5 years.

### Option A (default): sync once at boot

After the boot jump, chrony keeps rejecting pc1 while pc1 has no internet. pc5's clock then runs on its own and drifts about 30 ppm, roughly 2.6 s per day. That's fine for a session.

### Option B (`--bridge`): stay locked to pc1 continuously

`pc1_time_bridge.py` queries pc1 every second and passes the result to chrony as a local reference clock (chrony's `refclock SOCK` feature). chrony then treats pc1's time as a normal source and keeps pc5 locked to it indefinitely, whatever pc1's flag says. `install.sh --bridge` adds this line to `/etc/chrony/chrony.conf`:

```
refclock SOCK /var/run/chrony.pc1.sock refid PC1 poll 2 precision 1e-4
```

## Install (on pc5 host)

The folder is deployed with the rest of `app/` to `~/.htxgrrt/bin/tmms_ws/timesync/`.

```bash
cd ~/.htxgrrt/bin/tmms_ws/timesync
sudo ./install.sh              # Option A
sudo ./install.sh --bridge     # Option A + B
sudo ./install.sh --uninstall
```

`install.sh` comments out `hwclock -s` in `/etc/rc.local` and keeps a backup at `/etc/rc.local.bak`. Changes take effect on the next boot. Re-run `install.sh` after changing any file here.

## Verify

```bash
systemctl status tmms-time-sync          # result of the boot sync
journalctl -u tmms-time-sync -b
systemctl list-dependencies --after supervisor | grep tmms   # supervisor waits for it
chronyc tracking                          # Leap status should be Normal
chronyc sources                           # ^* 192.168.123.161 (pc1 synced) or #* PC1 (bridge)
timedatectl
python3 pc1_time_check.py                 # pc1 time, sync status, offset vs this machine
```

`pc1_time_check.py` has no ROS dependency and runs on the laptop or on pc5. Exit codes:
- 0: pc1 synchronised
- 1: pc1 not synchronised
- 2: no reply

## Background notes

- **NTP carries no timezone.** pc1's timezone is irrelevant, and pc5's `Asia/Singapore` only changes how the time is displayed. When pc5 is at 1970, the timezone shows `+0730`, because Singapore was UTC+7:30 then.
- **`makestep 1 3` in pc5's chrony.conf:** chrony jumps the clock if it's more than 1 s off, but only during its first 3 accepted updates. After that it only adjusts gradually, at most about 83 ms per second, which is useless for big errors. Updates aren't counted while pc1 is rejected, so a late-syncing pc1 still triggers a jump. `sudo chronyc makestep` forces a jump at any time.
- **pc1's chrony can't be queried remotely** (`chronyc -h 192.168.123.161` fails with "506 Cannot talk to daemon"). Only its NTP replies are visible from outside.
- **Earlier states of pc5's chrony.conf:** before this work it pointed at the internet pools plus pc1 (see `/etc/chrony/chrony.conf.bak`). Now it's `server 192.168.123.161 iburst prefer minpoll 4 maxpoll 6`.

## Open items

- [ ] Ask Unitree to add `local stratum 10` to pc1's chrony config, so pc1 serves time without internet.
- [ ] Check whether Unitree's pc5 carrier board has a backup-battery holder or connector for the clock chip (it needs a 1.85–5.5 V lithium coin cell). A battery alone isn't enough: `rtc0` would also need writing (`hwclock -w -f /dev/rtc0`) once synced and at shutdown.
- [ ] `busybox` is missing on pc5, so the `devmem` / GPIO PP.06 setup in `/etc/rc.local` fails on every boot. Check with Unitree what it's for.
