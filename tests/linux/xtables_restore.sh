#!/bin/sh
# iptables-restore of the rules Android's netd installs (its logcat under vmia showed each of
# these failing), and of rules Linux's x_tables refuses, with the host's iptables-legacy: each file
# applied, then the tables read back (counters left out). The same natively, in a network
# namespace of its own, and under vmia (tests/linux/run.sh compares them):
#
#   unshare -n sh tests/linux/xtables_restore.sh          # natively (root)
#   VMIA run --root / /bin/sh tests/linux/xtables_restore.sh   # one instance's tables
#
# Prints SKIPPED and exits 0 where iptables-legacy-restore is not installed.
set -u
restore=/usr/sbin/iptables-legacy-restore
save=/usr/sbin/iptables-legacy-save
if [ ! -x "$restore" ] || [ ! -x "$save" ]; then
    echo "SKIPPED: no $restore"
    exit 0
fi

apply() { # name: the rules on stdin
    if "$restore" --noflush >/dev/null 2>&1; then echo "$name: ok"; else echo "$name: refused"; fi
}

name=nat; apply <<'RULES'
*nat
:PREROUTING ACCEPT [0:0]
:INPUT ACCEPT [0:0]
:OUTPUT ACCEPT [0:0]
:POSTROUTING ACCEPT [0:0]
:oem_nat_pre - [0:0]
:tetherctrl_nat_POSTROUTING - [0:0]
-A PREROUTING -j oem_nat_pre
-A POSTROUTING -j tetherctrl_nat_POSTROUTING
COMMIT
RULES

name=firewall; apply <<'RULES'
*filter
:fw_dozable - [0:0]
:fw_standby - [0:0]
:tetherctrl_FORWARD - [0:0]
-A fw_dozable -m owner --uid-owner 0-9999 -j RETURN
-A fw_dozable -m owner ! --uid-owner 0-4294967294 -j RETURN
-A fw_dozable -p esp -j RETURN
-A fw_dozable -i lo -j RETURN
-A fw_dozable -o lo -j RETURN
-A fw_dozable -p tcp --tcp-flags RST RST -j RETURN
-A fw_dozable -j DROP
-A fw_standby -i lo -j RETURN
-A fw_standby -o lo -j RETURN
-A fw_standby -p tcp --tcp-flags RST RST -j RETURN
-A tetherctrl_FORWARD -j DROP
COMMIT
RULES

name=strict; apply <<'RULES'
*filter
:st_penalty_log - [0:0]
:st_penalty_reject - [0:0]
:st_clear_caught - [0:0]
:st_clear_detect - [0:0]
-A st_penalty_log -j CONNMARK --or-mark 0x1000000
-A st_penalty_log -j NFLOG --nflog-group 0
-A st_penalty_reject -j CONNMARK --or-mark 0x2000000
-A st_penalty_reject -j NFLOG --nflog-group 0
-A st_penalty_reject -j REJECT
-A st_clear_detect -m connmark --mark 0x2000000/0x2000000 -j REJECT
-A st_clear_detect -m connmark --mark 0x1000000/0x1000000 -j RETURN
-A st_clear_detect -p tcp -m u32 --u32 "0>>22&0x3C@ 12>>26&0x3C@ 0&0xFFFF0000=0x16030000 &&0>>22&0x3C@ 12>>26&0x3C@ 4&0x00FF0000=0x00010000" -j CONNMARK --or-mark 0x1000000
-A st_clear_detect -p udp -m u32 --u32 "0>>22&0x3C@ 8&0xFFFF0000=0x16FE0000 &&0>>22&0x3C@ 20&0x00FF0000=0x00010000" -j CONNMARK --or-mark 0x1000000
-A st_clear_detect -m connmark --mark 0x1000000/0x1000000 -j RETURN
-A st_clear_detect -p tcp -m state --state ESTABLISHED -m u32 --u32 "0>>22&0x3C@ 12>>26&0x3C@ 0&0x0=0x0" -j st_clear_caught
-A st_clear_detect -p udp -j st_clear_caught
-A st_clear_detect -p tcp --tcp-flags RST RST -j REJECT --reject-with tcp-reset
COMMIT
RULES

name=tcpmss; apply <<'RULES'
*mangle
:tetherctrl_mangle_FORWARD - [0:0]
-A FORWARD -j tetherctrl_mangle_FORWARD
-A tetherctrl_mangle_FORWARD -p tcp --tcp-flags SYN SYN -j TCPMSS --clamp-mss-to-pmtu
COMMIT
RULES

# What x_tables refuses: REJECT outside the filter table; a TCP reset for a rule that is not TCP's;
# TCPMSS without a SYN match, or clamping from INPUT; tcp's match for UDP.
name=reject-in-mangle; apply <<'RULES'
*mangle
-A OUTPUT -j REJECT
COMMIT
RULES
name=reset-not-tcp; apply <<'RULES'
*filter
-A OUTPUT -p udp -j REJECT --reject-with tcp-reset
COMMIT
RULES
name=tcpmss-without-syn; apply <<'RULES'
*mangle
-A OUTPUT -p tcp -j TCPMSS --clamp-mss-to-pmtu
COMMIT
RULES
name=tcpmss-from-input; apply <<'RULES'
*mangle
:clamp - [0:0]
-A INPUT -j clamp
-A clamp -p tcp --tcp-flags SYN SYN -j TCPMSS --clamp-mss-to-pmtu
COMMIT
RULES

for table in filter mangle nat; do
    "$save" -t $table | sed -e '/^#/d' -e 's/ \[[0-9]*:[0-9]*\]$//'
done
echo DONE
