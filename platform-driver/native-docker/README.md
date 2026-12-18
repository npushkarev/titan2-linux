# Docker on R89

Docker runs on R89 with no flash, from `ansible/playbooks/native-docker.yml`. R89 lacks several things Docker
expects, and this works around each one.

| R89 lacks | Here |
| --- | --- |
| overlay, bridge, veth, tun and fuse | Built out of tree from the SDK's own source by `kernel/build.sh`, with no change to the kernel. They load by path, because the kernel cannot call modprobe. |
| `CONFIG_POSIX_MQUEUE`, a bool | `t2_mqueue_stub` registers an empty `mqueue` filesystem, so the runtime's mount succeeds. `mq_open(3)` keeps failing. |
| `bpf(2)`, needed for runc's device filter on cgroup2 | The `runc` wrapper passes `--rootless=true`, with the cgroupfs driver. A cgroup v1 devices list around containerd replaces the filter. |
| netfilter | `daemon.json` turns off iptables. Published ports go through docker-proxy, and bind to 127.0.0.1 unless asked otherwise, as R89 has no firewall. |

Docker starts on the first use of its socket, and `t2-docker-prepare` loads the modules then. A boot never depends
on them.

The device list is the only thing between a default container and the raw disk: such a container has `CAP_MKNOD`. So
`t2-devcg-exec` stops containerd from starting if it cannot join the list. dockerd itself runs outside the list, so do
not install `docker-buildx`, which runs build steps from dockerd, without wrapping dockerd too.

## Installing

```sh
platform-driver/native-docker/kernel/build.sh ~/.cache/titan2-native/docker   # prints the hash for the role's defaults
ansible-playbook -i INVENTORY ansible/playbooks/native-docker.yml
ansible/bin/titan2-native-apt --inventory INVENTORY ansible/playbooks/native-apt.yml -e '{"native_apt_install": ["docker.io"]}'
ansible-playbook -i INVENTORY ansible/playbooks/native-docker.yml
```

## Measured on the phone, 2026-11-06

- All eight modules load with no oops. A bridge, a veth pair and an overlay mount work.
- `docker run --rm hello-world` prints its greeting. `docker info` shows cgroupfs and overlayfs.
- `docker run -d -p 8080:80 ... busybox httpd` answers `curl http://127.0.0.1:8080/`.
- `mknod` of a block device in a default container is refused.
- The modem, Lomiri and the power key kept working. No unit failed.

## What does not work on R89

- A container on the default bridge has no outbound network, as there is no NAT. Use `--network host`, also for
  `docker build`. The phone's own uplink is limited while the operator limits the SIM.
- No images from a registry until the phone has internet. Until then, on the Mac: `docker pull --platform linux/arm64
  IMAGE`, `docker save`, copy, and `docker load` on the phone.
- No `--cpus`, no per-container device rules, no amd64 images, no firewall. These need a kernel with `BPF_SYSCALL`,
  netfilter and `BINFMT_MISC`, which means a flash and the owner's fresh yes.
