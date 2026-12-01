#!/bin/bash
pkill -f "socat.*pico9p" 2>/dev/null
sleep 1
rm -f /tmp/pico9p.sock
socat UNIX-LISTEN:/tmp/pico9p.sock,fork /dev/ttyACM1,raw,echo=0,b115200 &
SOCAT=$!
sleep 1

echo "=== stat / ==="
timeout 10 /opt/plan9port-master/bin/9p -a unix!/tmp/pico9p.sock stat / 2>&1
echo "exit: $?"

echo "=== stat /dev ==="
timeout 10 /opt/plan9port-master/bin/9p -a unix!/tmp/pico9p.sock stat /dev 2>&1
echo "exit: $?"

echo "=== stat /dev/gpio0 ==="
timeout 10 /opt/plan9port-master/bin/9p -a unix!/tmp/pico9p.sock stat /dev/gpio0 2>&1
echo "exit: $?"

echo "=== stat /flash ==="
timeout 10 /opt/plan9port-master/bin/9p -a unix!/tmp/pico9p.sock stat /flash 2>&1
echo "exit: $?"

echo "=== read /dev/gpio0 ==="
timeout 10 /opt/plan9port-master/bin/9p -a unix!/tmp/pico9p.sock read /dev/gpio0 2>&1
echo "exit: $?"

echo "=== write '1' to /dev/gpio0 ==="
echo -n "1" | timeout 10 /opt/plan9port-master/bin/9p -a unix!/tmp/pico9p.sock write /dev/gpio0 2>&1
echo "exit: $?"

echo "=== read /dev/gpio0 after write ==="
timeout 10 /opt/plan9port-master/bin/9p -a unix!/tmp/pico9p.sock read /dev/gpio0 2>&1
echo "exit: $?"

kill $SOCAT 2>/dev/null
