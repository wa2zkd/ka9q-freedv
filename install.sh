#!/usr/bin/env bash
set -euo pipefail

usage() {
    cat <<'EOF'
Usage: ./install.sh [--radio NAME] [--interface IFACE] [--port PORT]
                    [--nginx-site FILE | --no-nginx]

Build and install the optional FreeDV receiver on Debian or Ubuntu.
The radio defaults to ka9q-web's STATUS setting, or hf.local.
The multicast interface defaults to lo. A new install uses the first
free loopback port from 8098 to 8110 unless --port is supplied.
Existing FreeDV settings are kept. The standard ka9q-web nginx site
is updated automatically when enabled. Use --no-nginx for standalone use.
EOF
}

fail() { printf '%s\n' "$*" >&2; exit 1; }
as_root() { if (( EUID == 0 )); then "$@"; else sudo "$@"; fi; }

source_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
radio= interface=lo port= nginx_site=
configure_nginx=yes
while (($#)); do
    case $1 in
        --help|-h) usage; exit 0 ;;
        --no-nginx) configure_nginx=no; shift ;;
        --radio|--interface|--port|--nginx-site)
            (($# >= 2)) || fail "$1 needs a value."
            case $1 in
                --radio) radio=$2 ;;
                --interface) interface=$2 ;;
                --port) port=$2 ;;
                --nginx-site) nginx_site=$2 ;;
            esac
            shift 2 ;;
        *) fail "Unknown option $1. Run ./install.sh --help." ;;
    esac
done

prefix=/opt/ka9q-freedv
env_file=/etc/ka9q-freedv.env
web_status=/etc/radio/ka9q-web-status.conf
if [[ -z $radio && -r $web_status ]]; then
    radio=$(sed -nE 's/^[[:space:]]*STATUS[[:space:]]*=[[:space:]]*([^[:space:]#]+).*/\1/p' "$web_status" | tail -n 1)
    radio=${radio%\"}; radio=${radio#\"}
    radio=${radio%\'}; radio=${radio#\'}
fi
radio=${radio:-hf.local}
[[ $radio =~ ^[[:alnum:]_.:-]+$ ]] || fail "Invalid radiod name. Set it with --radio."
[[ $interface =~ ^[[:alnum:]_.:-]+$ ]] || fail "Invalid multicast interface."
if [[ -n $port ]]; then
    [[ $port =~ ^[1-9][0-9]{0,4}$ ]] && ((port <= 65535)) || fail "Invalid port."
fi

if ! command -v cmake >/dev/null || ! command -v git >/dev/null ||
   ! command -v cc >/dev/null || ! command -v make >/dev/null ||
   ! command -v curl >/dev/null || ! command -v ss >/dev/null ||
   ! pkg-config --exists libevent_extra libevent_core samplerate sndfile; then
    command -v apt-get >/dev/null || fail 'Install the build prerequisites listed in README.md.'
    as_root apt-get update
    as_root apt-get install -y --no-install-recommends \
        build-essential ca-certificates cmake curl git iproute2 pkg-config \
        libevent-dev libsamplerate0-dev libsndfile1-dev
fi

if [[ ${DESTDIR:-} ]]; then
    port=${port:-8098}
    configure_nginx=no
elif [[ -e $env_file ]]; then
    existing_port=$(sed -nE 's/.*--http-port[[:space:]]+([0-9]+).*/\1/p' "$env_file" | tail -n 1)
    existing_port=${existing_port:-8088}
    if [[ $port && $port != "$existing_port" ]]; then
        fail "The existing service uses port $existing_port. To change it, edit $env_file first."
    fi
    port=$existing_port
elif [[ $port ]]; then
    [[ -z $(ss -Hlt "sport = :$port") ]] || fail "Port $port is busy. Choose a free --port."
else
    for candidate in {8098..8110}; do
        if [[ -z $(ss -Hlt "sport = :$candidate") ]]; then
            port=$candidate
            break
        fi
    done
    [[ $port ]] || fail 'Ports 8098–8110 are busy. Choose a free --port.'
fi

if [[ $configure_nginx == no ]]; then
    nginx_site=
elif [[ -z $nginx_site && -e /etc/nginx/sites-enabled/nginx-ka9q-web.conf ]]; then
    nginx_site=/etc/nginx/sites-enabled/nginx-ka9q-web.conf
fi

tune_program=/usr/local/bin/tune
if [[ ! ${DESTDIR:-} && ! -e $env_file && ! -x $tune_program ]]; then
    tune_program=$(command -v tune) || fail 'Install ka9q-radio with its tune command first.'
    [[ $tune_program =~ ^/[[:alnum:]_./-]+$ && -x $tune_program ]] ||
        fail 'The tune command needs an executable path without spaces or quotes.'
fi

work=$(mktemp -d "${TMPDIR:-/tmp}/ka9q-freedv-install.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT
if [[ $nginx_site ]]; then
    nginx_site=$(realpath -e -- "$nginx_site") || fail 'The specified nginx site does not exist.'
    cp -- "$nginx_site" "$work/nginx.original"
    awk -v port="$port" '
        /^[[:space:]]*location[[:space:]]+(\^~[[:space:]]+)?\/freedv\/[[:space:]]*\{[[:space:]]*$/ {
            in_freedv = 1
            routes++
        }
        in_freedv && /^[[:space:]]*proxy_pass[[:space:]]+http:\/\/127\.0\.0\.1:[0-9]+\/;/ {
            sub(/127\.0\.0\.1:[0-9]+/, "127.0.0.1:" port)
            proxies++
        }
        in_freedv && /^[[:space:]]*}/ { in_freedv = 0 }
        { print }
        END { if (routes != 1 || proxies != 1) exit 1 }
    ' "$work/nginx.original" > "$work/nginx.updated" ||
        fail 'Could not find the standard /freedv/ route. Use the ka9q-web 2.97.1 site or pass --no-nginx.'
    if cmp -s "$work/nginx.original" "$work/nginx.updated"; then nginx_site=; fi
fi

rade_commit=9d7a950dd6139d3a054a57a98aa19fae52471f6c
rade_source=${FREEDV_RADE_SOURCE:-"$work/rade-src"}
if [[ ! ${FREEDV_RADE_SOURCE:-} ]]; then
    git clone --depth 1 --branch v2.0.0 https://github.com/freedv/rade_c.git "$rade_source"
fi
[[ $(git -C "$rade_source" rev-parse HEAD) == "$rade_commit" ]] || fail 'Expected the pinned RADE v2.0.0 source.'
jobs=${FREEDV_JOBS:-2}
opus_options=()
if [[ ${FREEDV_OPUS_TARBALL:-} ]]; then
    opus_options+=("-DOPUS_URL=$FREEDV_OPUS_TARBALL"
        "-DOPUS_URL_HASH=SHA256=6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1")
fi
cmake -S "$rade_source" -B "$work/rade" -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$work/rade-install" -DCMAKE_INSTALL_LIBDIR=lib "${opus_options[@]}"
cmake --build "$work/rade" --parallel "$jobs"
DESTDIR= cmake --install "$work/rade"

stage=$work/stage
cmake -S "$source_dir" -B "$work/app" -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_PREFIX_PATH="$work/rade-install" -DCMAKE_INSTALL_PREFIX="$prefix" \
    -DCMAKE_INSTALL_LIBDIR=lib '-DCMAKE_INSTALL_RPATH=$ORIGIN/../lib'
cmake --build "$work/app" --parallel "$jobs"
DESTDIR=$stage cmake --install "$work/app"
install -d "$stage$prefix/lib" "$stage$prefix/share/doc"
cp -a "$work/rade-install/lib/"librade.so.2* "$stage$prefix/lib/"
cp -a "$work/rade-install/share/doc/rade_c" "$stage$prefix/share/doc/"
install -Dm644 "$source_dir/systemd/ka9q-freedv.service" "$stage/etc/systemd/system/ka9q-freedv.service"
printf "KA9Q_FREEDV_ARGS='--bind 127.0.0.1 --http-port %s --dial-radio %s --interface %s --tune-program %s'\n" \
    "$port" "$radio" "$interface" "$tune_program" > "$stage$env_file"

if [[ ${DESTDIR:-} ]]; then
    mkdir -p -- "$DESTDIR"
    cp -a "$stage/." "$DESTDIR/"
    printf 'Staged FreeDV in %s.\n' "$DESTDIR"
    exit 0
fi

as_root bash -s -- "$stage" "$work" "$port" "$nginx_site" <<'INSTALL'
set -Eeuo pipefail
stage=$1 work=$2 port=$3 nginx_site=$4
prefix=/opt/ka9q-freedv
settings=/etc/ka9q-freedv.env
unit=ka9q-freedv.service
unit_file=/etc/systemd/system/$unit
[[ ! -L $prefix ]] || { printf 'The install path is a symlink.\n' >&2; exit 1; }
if [[ $nginx_site ]]; then cmp -s "$nginx_site" "$work/nginx.original"; fi

backup=$(mktemp -d /var/backups/ka9q-freedv.XXXXXXXX)
if [[ -e $prefix ]]; then cp -a "$prefix" "$backup/decoder"; fi
if [[ $nginx_site ]]; then cp -p "$nginx_site" "$backup/nginx-site"; fi
systemctl is-active --quiet "$unit" && was_active=yes || was_active=no
systemctl is-enabled --quiet "$unit" && was_enabled=yes || was_enabled=no
[[ -e $settings ]] && had_settings=yes || had_settings=no
[[ -e $unit_file ]] && had_unit=yes || had_unit=no

rollback() {
    local status=$?
    trap - ERR
    set +e
    printf 'Installation failed. Restoring the previous setup from %s.\n' "$backup" >&2
    systemctl stop "$unit"
    if [[ $was_enabled == no ]]; then systemctl disable "$unit"; fi
    if [[ -e $prefix ]]; then mv "$prefix" "$backup/failed-decoder"; fi
    if [[ -e $backup/decoder ]]; then cp -a "$backup/decoder" "$prefix"; fi
    if [[ $had_settings == no ]]; then rm -f -- "$settings"; fi
    if [[ $had_unit == no ]]; then rm -f -- "$unit_file"; fi
    systemctl daemon-reload
    if [[ $was_active == yes ]]; then systemctl start "$unit"; fi
    if [[ $nginx_site ]]; then
        cp -p "$backup/nginx-site" "$nginx_site"
        if nginx -t && systemctl is-active --quiet nginx; then systemctl reload nginx; fi
    fi
    exit "$status"
}

trap rollback ERR
install -d "$prefix"
cp --remove-destination -a --no-preserve=ownership "$stage$prefix/." "$prefix/"
if [[ $had_settings == no ]]; then install -m644 "$stage$settings" "$settings"; fi
if [[ $had_unit == no ]]; then install -m644 "$stage$unit_file" "$unit_file"; fi
systemctl daemon-reload
systemctl restart "$unit"

ready=no
for attempt in {1..20}; do
    if systemctl is-active --quiet "$unit" &&
        curl --noproxy '*' --max-time 2 -fsS "http://127.0.0.1:$port/api/channels" 2>/dev/null |
            grep -Fq '"channels":['; then
        ready=yes
        break
    fi
    sleep 0.25
done
[[ $ready == yes ]]
if [[ $nginx_site ]]; then
    cat "$work/nginx.updated" > "$nginx_site"
    nginx -t
    if systemctl is-active --quiet nginx; then systemctl reload nginx; fi
fi
systemctl enable "$unit"
trap - ERR
printf 'FreeDV is installed and running on 127.0.0.1:%s. Backup: %s\n' "$port" "$backup"
INSTALL
