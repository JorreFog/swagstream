#!/bin/sh
log -t psamp "u=$(cut -d" " -f1 /proc/uptime)"
end=$(( $(cut -d. -f1 /proc/uptime) + $1 ))
while [ $(cut -d. -f1 /proc/uptime) -lt $end ]; do
  read u x < /proc/uptime; read c < /sys/class/power_supply/battery/current_now; read b < /sys/class/backlight/panel0-backlight/brightness; echo "$u $b $c 0"
done
