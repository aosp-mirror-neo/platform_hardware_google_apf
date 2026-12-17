# apf_fw_test: APFv8 Wi-Fi firmware tests

An APF program runs in the Wi-Fi firmware and decides for each received packet:
pass it to the host, drop it, or answer it. This tool generates three APF test
programs for your network, plus the steps to run each one. Run them in this order:

1. `inject_rx`: the firmware builds a packet and gives it to the host.
2. `timer`: the firmware sends a ping every second, also while the host sleeps.
3. `standby`: while the host sleeps, all IPv4 traffic is dropped except TCP to
   port 8010.

The programs follow the Android CTS (`ApfIntegrationTest`) and the Android low
power standby filter, so a firmware that passes them should pass those too.

## Machines

- DUT: the device with the Wi-Fi firmware. You need a root shell, `apf_tool`
  (source: `hardware/google/apf/tools/apf_tool.c`, build with `tools/mk.sh`) and
  `nc` or `socat`. Nothing else may install APF programs on it.
- SUT: a Linux PC on the same Wi-Fi network. It builds this tool and sends the
  test traffic. You need `make`, `cc`, `ping`, `tcpdump` and `nc`.

Check that the DUT and the SUT can ping each other.

## 1. Enable APF on the DUT

    apf_tool wlan0 enable 4096
    apf_tool wlan0 get_info          # note the "Version" number
    apf_tool wlan0 get_ram_size      # note the size

## 2. Generate the programs on the SUT

    make                             # outside this source tree: make APF_SRC=<path to hardware/google/apf>
    cp example.conf my.conf          # fill in the required values
    ./apf_fw_test -c my.conf selftest
    ./apf_fw_test -c my.conf gen

`selftest` runs the programs on Google's reference APF interpreter on the SUT. It
must print `All tests passed.` It does not test your firmware.

How `gen` makes the programs:

    my.conf (your IPs, MACs, APF version, RAM size)
      + the test logic in apf_fw_test.c
      -> the C APF generator (hardware/google/apf/generator)
      -> out/<test>.hex        the program: APF bytecode written as hex text
         out/<test>.steps.txt  what the program does, and the test steps
         out/clear.hex         empty program: passes everything, resets the counters
         out/stop.hex          1-byte program: passes everything, keeps the counters
         out/debug/            disassembly of each program, only for firmware debugging

Do not edit the `.hex` files. Change `my.conf` and run `gen` again.

## 3. Copy the programs to the DUT

    scp -r out root@<dut_ip>:/tmp/    # then run every [DUT] command in /tmp

Copying does not install anything. `apf_tool wlan0 write $(cat out/<x>.hex)`
installs a program; the steps tell you when.

## 4. Run the tests

Open `out/<test>.steps.txt` and do each step. `[DUT]` and `[SUT]` say where to run
a command. Each step says what must happen for a PASS.

The steps read counters: numbers in APF RAM that the program increments.
`decode` prints them (see the sample run below). In every test, `PASSED_ALLOCATE_FAILURE` and `PASSED_TRANSMIT_FAILURE` must be 0.

`timer` and `standby` need the DUT host to sleep: system suspend, not only
screen off, with Wi-Fi still connected. The firmware must call `apf_suspend()`
when the host sleeps and `apf_resume()` when it wakes. Check your platform's
suspend log to see when the host slept and woke.

## Results

- PASS: every PASS line in the steps holds.
- FAIL: a PASS line does not hold on a working setup.
- Run again: the setup was wrong (the DUT and the SUT cannot ping, the host did
  not sleep, or other traffic woke it).

Before you clean up a failed run, keep `tcpdump.txt`, `ram.txt` and your notes.

## Sample run

A real run that passed, on a Linux VM with `mac80211_hwsim` and the kernel APF
interpreter. DUT `wlan0` is 10.0.0.1, SUT `wlan1` is 10.0.0.2. A VM cannot
sleep, so "suspend the host" was replaced by calling `apf_suspend()` and
`apf_resume()`, and it lasted 10 s instead of 30 s. Only the key lines are shown.

Generate:

    [SUT] $ ./apf_fw_test -c my.conf gen
            wrote out/clear.hex   all-zero program: passes everything, resets the counters
            wrote out/stop.hex    1-byte program: passes everything, keeps the counters
            wrote out/inject_rx.hex  109-byte test program, steps in out/inject_rx.steps.txt
            wrote out/timer.hex      126-byte test program, steps in out/timer.steps.txt
            wrote out/standby.hex     35-byte test program, steps in out/standby.steps.txt
            wrote out/debug/      disassembly of each program (only for firmware debugging)

`inject_rx`:

    [DUT] $ apf_tool wlan0 write $(cat out/clear.hex)
            Successfully wrote 4096 bytes to APF RAM.
    [DUT] $ apf_tool wlan0 write $(cat out/inject_rx.hex)
            Successfully wrote 109 bytes to APF RAM.
    [DUT, terminal 2] $ nc -4 -u -l 5555
    [SUT] $ ping -c 3 -W 1 -s 120 10.0.0.1
            3 packets transmitted, 0 received, 100% packet loss, time 2079ms
    [DUT, terminal 2]
            APFv8 inject_rx OK
            APFv8 inject_rx OK
            APFv8 inject_rx OK
    [SUT] $ ping -c 3 -W 1 10.0.0.1
            3 packets transmitted, 3 received, 0% packet loss, time 2066ms
    [DUT] $ apf_tool wlan0 read > ram.txt
    [SUT] $ ./apf_fw_test decode ram.txt
            Counters (4096-byte RAM dump):
              TOTAL_PACKETS            7
              PASSED_ALLOCATE_FAILURE  0
              PASSED_TRANSMIT_FAILURE  0
              TIMER_RUNS               0
              TIMER_PING_REPLIES       0
              INJECTED_UDP             3
              STANDBY_ALLOWED          0
              STANDBY_DROPPED          0

`timer` (10 s awake, then 10 s suspended):

    [SUT, terminal 1] $ sudo tcpdump -l -ni wlan1 -tt 'icmp and host 10.0.0.1' | tee tcpdump.txt
    [DUT] $ apf_tool wlan0 write $(cat out/clear.hex)
    [DUT] $ apf_tool wlan0 write $(cat out/timer.hex)
    [SUT, terminal 1]
            1797654868.879889 IP 10.0.0.1 > 10.0.0.2: ICMP echo request, id 44808, seq 0, length 26
            1797654868.879903 IP 10.0.0.2 > 10.0.0.1: ICMP echo reply, id 44808, seq 0, length 26
            1797654869.911869 IP 10.0.0.1 > 10.0.0.2: ICMP echo request, id 44808, seq 0, length 26
            1797654869.911886 IP 10.0.0.2 > 10.0.0.1: ICMP echo reply, id 44808, seq 0, length 26
            ... (one request about every 1.024 s, awake and suspended, each with a reply)
    [DUT] $ apf_tool wlan0 write $(cat out/stop.hex)
            (no new request after this)
    [SUT] $ grep -c 'echo request, id 44808' tcpdump.txt
            20
    [SUT] $ grep -c 'echo reply, id 44808' tcpdump.txt
            20
    [SUT] $ ./apf_fw_test decode ram.txt
              TIMER_RUNS               20
              TIMER_PING_REPLIES       20

`standby`:

    [DUT] $ apf_tool wlan0 write $(cat out/clear.hex)
    [DUT] $ apf_tool wlan0 write $(cat out/standby.hex)
    Host awake:
    [SUT] $ ping -c 3 -W 1 10.0.0.1
            3 packets transmitted, 3 received, 0% packet loss, time 2060ms
    [SUT] $ nc -nvz -w 3 10.0.0.1 9000
            nc: connect to 10.0.0.1 port 9000 (tcp) failed: Connection refused
    Host suspended:
    [SUT] $ ping -c 3 -W 1 10.0.0.1
            3 packets transmitted, 0 received, 100% packet loss, time 2055ms
    [SUT] $ nc -nvz -w 3 10.0.0.1 9000
            nc: connect to 10.0.0.1 port 9000 (tcp) timed out: Operation now in progress
    [SUT] $ nc -nvz -w 15 10.0.0.1 8010
            nc: connect to 10.0.0.1 port 8010 (tcp) failed: Connection refused
    [SUT] $ ./apf_fw_test decode ram.txt
              STANDBY_ALLOWED          1
              STANDBY_DROPPED          6

"Connection refused" is an answer: the packet reached the host, which has no
server on that port. "timed out" means the packet was dropped.
`STANDBY_DROPPED` is 6: 3 pings plus 3 TCP SYNs to port 9000 (1 try and 2
retries).
