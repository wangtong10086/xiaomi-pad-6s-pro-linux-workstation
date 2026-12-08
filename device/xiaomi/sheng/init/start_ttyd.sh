#!/system/bin/sh
exec /system/bin/chroot /mnt/deb_root /usr/local/bin/ttyd -S -C /etc/ttyd/server.crt -K /etc/ttyd/server.key -p 7681 -i 127.0.0.1 -W /bin/bash -l
