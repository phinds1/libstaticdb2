#!/bin/bash
#
# Build and install dev RPMs on a remote host.
#
# Usage:   bin/install-rpm-remote.sh [-H root@czhd9rigis01]
#
# Builds the app + db RPMs locally (./mvn.sh install -Drpm=true), scp's them to the remote
# host's /tmp, then erases any prior install and installs the new RPMs via ssh. --nodeps because
# the RPM declares deps (e.g. /opt/jdk-25) that rpm can't verify on the target.
#
set -e
cd "$(dirname "$0")/.."

host=root@czhrigisrhel9

case "$1" in
  -h|--help|\?|help)
    echo "
Usage: $0 [-h|-H ...]
Options:
  -h, --help, ?, help   Show this help message
  -H, --host            host to deploy on e.g. root@czhd9rigis01
"
    exit 0
    ;;
  -H|--host)
    shift
    host=$1
    ;;
esac

echo "installing to $host"

make rpm

scp db2delta/target/rpmbuild/RPMS/x86_64/db2delta-1.0.?-*.x86_64.rpm    $host:/var/tmp/db2delta.x86_64.rpm

ssh $host '
rpm --erase db2delta  2>/dev/null || true
rpm --nodeps -ivh /var/tmp/db2delta.x86_64.rpm
rpm -q db2delta
'

