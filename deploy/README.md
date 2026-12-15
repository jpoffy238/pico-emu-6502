# Deploying CP/M apps to the Pi's disk image

`make deploy-apps` (repo root) builds CCP.COM/EDIT.COM/etc., and if any binary
changed, applies it to a copy of the Pi's live disk image with the Java
CpmDiskTool and uploads that image to a **drop box** on the Pi with scp.
`disk_server.py --incoming` verifies and swaps it in. No SSH shell, no sudo,
no service restart is needed from the dev machine.

## Dev machine
```
cp deploy/deploy.conf.example deploy/deploy.conf   # edit PI_HOST, paths
ssh-keygen -t ed25519 -f ~/.ssh/pico_deploy         # passphrase + ssh-agent
ssh-keyscan raspberrypi.local >> ~/.ssh/known_hosts # verify fingerprint on the Pi first
make deploy-apps            # FORCE=1 to redeploy every app
```
Needs mvn/java and cl65 (as the simpleCPU scripts already do). Deploy state is
kept in `build/deploy/deployed.sums`.

## Raspberry Pi (one-time)
```
sudo useradd -m -s /usr/sbin/nologin deploy
sudo usermod -aG pi deploy                         # so it can READ the live image
mkdir -p /home/pi/incoming /home/pi/disk-images
sudo chown deploy:pi /home/pi/incoming && sudo chmod 2770 /home/pi/incoming
chmod g+rx /home/pi /home/pi/disk-images && chmod g+r /home/pi/disk-images/*.img
```
Put the *public* key in `/home/deploy/.ssh/authorized_keys`, optionally
prefixed with `from="192.168.1.0/24",restrict` (adjust the subnet). Then lock
the account to file transfer only, in `/etc/ssh/sshd_config.d/deploy.conf`:
```
Match User deploy
    PasswordAuthentication no
    ForceCommand internal-sftp
    AllowTcpForwarding no
    X11Forwarding no
```
(`scp` must use the SFTP protocol - the default since OpenSSH 9.0.)

`disk_server.service` already passes `--incoming /home/pi/incoming`; the server
user (`pi`) must be able to delete files in that dir (group `pi`, mode 2770
above does this).

## Behaviour to know
- The image is verified (sha256 sidecar, `SCPU` header, geometry, exact size).
  Bad uploads go to `<image_dir>/rejected/`; the replaced image is kept in
  `<image_dir>/backups/` (last 5). Everything is in the server's journal.
- The swap happens at the Pico's next SELECT (or at server start), never
  mid-command. **Reset the Pico afterwards** so BDOS re-reads the directory.
- Pi-side CP/M writes made between the pull and the swap are lost.
