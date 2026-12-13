#!/usr/bin/env bash

# Moves all clients from the running bunker-relay@ instance to the other one, without downtime.
# Starts bunker-relay@a if none is running. Needs the bunker-relay@.service unit of docs/DEPLOYMENT.md.
# Run it as root.

set -euo pipefail

running=()
while read -r unit; do running+=("$unit"); done < <(systemctl list-units 'bunker-relay@*.service' --state=running --plain --no-legend | awk '{print $1}')

if [ "${#running[@]}" -eq 0 ]; then
    systemctl enable --now bunker-relay@a.service
    exit 0
fi

if [ "${#running[@]}" -gt 1 ]; then
    echo "Several instances are running (${running[*]}), stop all but one" >&2
    exit 1
fi

old="${running[0]}"
if [ "$old" = "bunker-relay@a.service" ]; then new="bunker-relay@b.service"; else new="bunker-relay@a.service"; fi

systemctl start "$new"
newPid=$(systemctl show -p MainPID --value "$new")

# The old instance must keep the port until the new one listens on it
for i in $(seq 100); do
    if [[ $(ss -Hltnp) == *"pid=$newPid,"* ]]; then break; fi

    if [ "$i" -eq 100 ] || ! systemctl is-active --quiet "$new"; then
        echo "$new didn't start listening, clients stay on $old" >&2
        systemctl stop "$new"
        exit 1
    fi

    sleep 0.1
done

# The old instance closes all connections with code 1012, and exits 3 seconds later
kill -USR1 "$(systemctl show -p MainPID --value "$old")"
systemctl disable --quiet "$old"
systemctl enable --quiet "$new"

echo "Clients moved from $old to $new"
