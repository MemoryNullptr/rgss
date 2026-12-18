#!/bin/bash
# Para a compilacao em andamento no WSL (pode ser retomada depois: ela continua de onde parou).
for name in build.sh make ninja meson clang clang++ cmake cc1 ld.lld configure miniruby ruby; do
  pkill -9 -x "$name" 2>/dev/null
done
pkill -9 -f "android/build.sh" 2>/dev/null
pkill -9 -f "wsl-build.sh" 2>/dev/null
pkill -9 -f "android-ndk-r27d" 2>/dev/null
sleep 1
echo "processos que sobraram: $(ps -eo comm= | grep -v -E '^(ps|bash|sh|init|grep|sleep|wsl-stop.sh|SessionLeader|Relay|systemd.*|login|dbus.*|agetty|cron|rsyslogd|snapd|unattended.*|networkd.*|polkitd|udevd|sd-pam|\(sd-pam\)|init-systemd.*|wslinfo|plan9|sort|uniq|tr)$' | sort | uniq -c | tr '\n' ' ')"
echo "carga: $(cut -d' ' -f1-3 /proc/loadavg)"
