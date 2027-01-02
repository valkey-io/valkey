#!/usr/bin/python3
"""
==========================================================================
run.py - script for test client for Valkey Over RDMA (Linux only)
--------------------------------------------------------------------------
Copyright (C) 2024  zhenwei pi <pizhenwei@bytedance.com>

This work is licensed under BSD 3-Clause, License 1 of the COPYING file in
the top-level directory.
==========================================================================
"""
import json
import os
import socket
import subprocess
import netifaces
import time
import argparse
import sys
import signal
import rdma_env

RDMA_PORT = 6379
IO_THREADS = 4
BENCH_TIMEOUT = 120
RXE_TEST_NETDEV = rdma_env.TEST_NETDEV
RXE_TEST_DEVICE = "rxe_" + RXE_TEST_NETDEV
RXE_TEST_IP = rdma_env.TEST_IP


def build_program():
    valkeydir = os.path.dirname(os.path.abspath(__file__)) + "/../.."
    cmd = "make -C " + valkeydir + "/tests/rdma"
    p = subprocess.Popen(cmd, shell=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    outs, _ = p.communicate()
    if p.returncode:
        print("---------------\n" + outs.decode() + "---------------\n")
        print("Valkey Over RDMA build rdma-test [FAILED]")
        return 1

    print("Valkey Over RDMA build rdma-test program [OK]")
    return 0


def ipaddr_from_iface(iface):
    addrs = netifaces.ifaddresses(iface)
    if netifaces.AF_INET in addrs:
        return addrs[netifaces.AF_INET][0]["addr"]
    if netifaces.AF_INET6 in addrs:
        return addrs[netifaces.AF_INET6][0]["addr"]
    return None


def is_rdma_port_active(ibclass, dev):
    try:
        with open(os.path.join(ibclass, dev, "ports", "1", "state")) as fp:
            return fp.read().strip().startswith("4:")
    except OSError:
        return False


def find_rdma_ip_from_sysfs(expected_dev=None):
    # Ex, /sys/class/infiniband/mlx5_0
    # Ex, /sys/class/infiniband/rxe_eth0
    # Ex, /sys/class/infiniband/siw_eth0
    ibclass = "/sys/class/infiniband/"
    try:
        devices = os.listdir(ibclass)
    except OSError:
        return None

    candidates = [expected_dev] if expected_dev else sorted(devices)

    for dev in candidates:
        if dev not in devices:
            continue
        if not is_rdma_port_active(ibclass, dev):
            continue

        # A RoCE device can expose several GID entries. Use one that has a
        # non-zero GID and maps to a netdev with an IP address.
        ndevs = os.path.join(ibclass, dev, "ports", "1", "gid_attrs", "ndevs")
        try:
            gid_indexes = sorted(os.listdir(ndevs), key=int)
        except (OSError, ValueError):
            continue

        for gid_index in gid_indexes:
            try:
                with open(os.path.join(ndevs, gid_index)) as fp:
                    iface = fp.readline().strip()
                with open(os.path.join(ibclass, dev, "ports", "1", "gids", gid_index)) as fp:
                    gid = fp.readline().strip()
            except OSError:
                continue

            if not iface or not gid.replace(":", "").strip("0"):
                continue
            if expected_dev and iface != RXE_TEST_NETDEV:
                continue
            ipaddr = ipaddr_from_iface(iface)
            if ipaddr is None or (expected_dev and ipaddr != RXE_TEST_IP):
                continue
            print("Valkey Over RDMA test prepare " + dev + " <" + iface + " " + ipaddr + "> [OK]")
            return ipaddr

    return None


def find_rdma_dev(install_rxe=False):
    # After rdma link add, the port and GID table can lag behind the device
    # node. When RXE was installed for this test, require that exact device;
    # an IP address alone cannot distinguish RXE from a hardware RDMA provider.
    expected_dev = RXE_TEST_DEVICE if install_rxe else None
    retries = 20 if install_rxe else 1
    for attempt in range(retries):
        ipaddr = find_rdma_ip_from_sysfs(expected_dev)
        if ipaddr is not None:
            return ipaddr
        if attempt + 1 < retries:
            time.sleep(0.2)

    return None


def print_server_log(logpath, label):
    try:
        with open(logpath, "r") as fp:
            content = fp.read()
    except OSError:
        return
    if not content:
        return
    print("Valkey Over RDMA valkey-server " + label + " log:")
    print("---------------\n" + content + "---------------\n")


def start_server(svrcmd, logpath):
    logfile = open(logpath, "w", buffering=1)
    svr = subprocess.Popen(svrcmd, shell=False, stdout=logfile, stderr=subprocess.STDOUT)
    try:
        svr.wait(1)
    except subprocess.TimeoutExpired:
        print("Valkey Over RDMA valkey-server start [OK]")
        return (svr, logfile, logpath)

    logfile.flush()
    logfile.close()
    print("Valkey Over RDMA valkey-server exited within 1s [FAILED]")
    print_server_log(logpath, "startup")
    svr.wait()
    return None


def stop_server(svr_state):
    if svr_state is None:
        return
    svr, logfile, _logpath = svr_state
    if svr.poll() is None:
        svr.kill()
    svr.wait()
    logfile.flush()
    logfile.close()


def run_cmd(name, cmd, timeout):
    start = time.time()
    try:
        result = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                timeout=timeout, text=True)
    except subprocess.TimeoutExpired as e:
        print("Valkey Over RDMA " + name + " timed out after " + str(timeout) + "s [FAILED]")
        if e.stdout:
            outs = e.stdout.decode() if isinstance(e.stdout, bytes) else e.stdout
            print("---------------\n" + outs + "---------------\n")
        return 1

    if result.returncode:
        print("Valkey Over RDMA " + name + " [FAILED]")
        print("---------------\n" + result.stdout + "---------------\n")
        return 1

    elapsed = time.time() - start
    print("Valkey Over RDMA " + name + " in " + str(round(elapsed, 2)) + "s [OK]")
    print(result.stdout)
    return 0


def server_base_cmd(svrpath, tmpdir, ipaddr):
    return [svrpath, "--port", "0", "--loglevel", "verbose", "--protected-mode", "yes",
            "--appendonly", "no", "--daemonize", "no", "--dir", tmpdir,
            "--rdma-port", str(RDMA_PORT), "--rdma-bind", ipaddr]


def test_cluster_rdma_endpoints(svrpath, clipath, tmpdir, ipaddr):
    listeners = []
    servers = []
    family = socket.AF_INET6 if ':' in ipaddr else socket.AF_INET
    tcp_ip = '::1' if family == socket.AF_INET6 else '127.0.0.1'
    try:
        for _ in range(6):
            sock = socket.socket(family)
            listeners.append(sock)
            sock.bind((tcp_ip, 0))
        ports = [s.getsockname()[1] for s in listeners]
    finally:
        for sock in listeners:
            sock.close()

    def cli(port, *args, options=(), error=None):
        destination = ipaddr if '--rdma' in options else tcp_ip
        result = subprocess.run([clipath, '-h', destination, '-p', str(port), '-t', '2', '-e', *options, *args],
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=8, text=True)
        if error is not None:
            if not result.returncode or error not in result.stdout:
                raise RuntimeError(result.stdout)
        else:
            result.check_returncode()
        return result.stdout.strip()

    def check_topology(observer, expected):
        shards = json.loads(cli(ports[observer], 'CLUSTER', 'SHARDS', options=('-3', '--json')))
        slots = json.loads(cli(ports[observer], 'CLUSTER', 'SLOTS', options=('-3', '--json')))
        for nodes in ({n['id']: n for shard in shards for n in shard['nodes']},
                      {n[2]: n[3] for slot in slots for n in slot[2:]}):
            if set(nodes) != set(ids):
                return False
            for node_id, port in zip(ids, expected):
                node = nodes[node_id]
                if port is None:
                    if 'rdma-ip' in node or 'rdma-port' in node:
                        return False
                elif (node.get('rdma-ip'), node.get('rdma-port')) != (ipaddr, port):
                    return False
        return True

    def wait_topology(observer, expected):
        for _ in range(80):
            if check_topology(observer, expected):
                return
            time.sleep(0.1)
        raise RuntimeError('Unexpected RDMA cluster topology')

    def enable_rdma(port):
        for _ in range(8):
            with socket.socket(family) as sock:
                sock.bind((tcp_ip, 0))
                candidate = sock.getsockname()[1]
            if candidate == RDMA_PORT:
                continue
            try:
                cli(port, 'CONFIG', 'SET', 'rdma-port', str(candidate))
                return candidate
            except subprocess.CalledProcessError as err:
                if 'Unable to listen on this port for RDMA' not in err.output:
                    raise
        raise RuntimeError('Could not allocate a test RDMA listener')

    def inbound_link_ctime(observer, peer_id):
        links = json.loads(cli(ports[observer], 'CLUSTER', 'LINKS', options=('-3', '--json')))
        for link in links:
            if link.get('direction') == 'from' and link.get('node') == peer_id:
                return link.get('create-time')
        return None

    try:
        for i, rdma_port in enumerate((RDMA_PORT, 0, 0)):
            cmd = server_base_cmd(svrpath, tmpdir, ipaddr) + [
                '--port', str(ports[i]), '--bind', tcp_ip, '--save', '', '--repl-diskless-sync-delay', '0',
                '--dbfilename', 'dump-rdma-cluster-{}.rdb'.format(i), '--enable-debug-command', 'local',
                '--cluster-enabled', 'yes', '--cluster-port', str(ports[3 + i]),
                '--cluster-config-file', 'nodes-rdma-{}.conf'.format(i),
                '--cluster-announce-ip', tcp_ip, '--rdma-port', str(rdma_port)]
            server = start_server(cmd, os.path.join(tmpdir, 'server-rdma-cluster-{}.log'.format(i)))
            if server is None:
                return 1
            servers.append(server)
        ids = [cli(p, 'CLUSTER', 'MYID') for p in ports[:3]]
        cli(ports[0], 'CLUSTER', 'ADDSLOTSRANGE', '0', '8191')
        cli(ports[1], 'CLUSTER', 'ADDSLOTSRANGE', '8192', '16383')
        cli(ports[0], 'CLUSTER', 'MEET', tcp_ip, str(ports[1]), str(ports[4]))
        cli(ports[2], 'CLUSTER', 'MEET', tcp_ip, str(ports[0]), str(ports[3]))
        for _ in range(80):
            if (ids[0] in cli(ports[2], 'CLUSTER', 'NODES') and
                    'cluster_state:ok' in cli(ports[0], 'CLUSTER', 'INFO')):
                break
            time.sleep(0.1)
        cli(ports[2], 'CLUSTER', 'REPLICATE', ids[0])
        cli(ports[0], 'SET', 'bar', 'rdma')
        wait_topology(1, (RDMA_PORT, None, None))
        if 'rdma-' in cli(ports[1], 'CLUSTER', 'NODES'):
            raise RuntimeError('CLUSTER NODES returned RDMA metadata')

        replica_rdma_port = enable_rdma(ports[2])
        expected = (RDMA_PORT, None, replica_rdma_port)
        wait_topology(0, expected)
        wait_topology(1, expected)
        prev_ctime = inbound_link_ctime(1, ids[0])
        if prev_ctime is None:
            raise RuntimeError('Missing inbound cluster link from node 0 to node 1')
        time.sleep(0.01)
        cli(ports[0], 'DEBUG', 'CLUSTERLINK', 'KILL', 'to', ids[1])
        for _ in range(80):
            new_ctime = inbound_link_ctime(1, ids[0])
            if new_ctime is not None and new_ctime != prev_ctime:
                break
            time.sleep(0.1)
        else:
            raise RuntimeError('Cluster link from node 0 to node 1 did not reconnect')
        if not check_topology(1, expected):
            raise RuntimeError('RDMA endpoint disappeared after cluster bus reconnect')
        cli(ports[0], 'CONFIG', 'SET', 'rdma-port', str(replica_rdma_port),
            error='Unable to listen on this port for RDMA')
        configured = json.loads(cli(ports[0], 'CONFIG', 'GET', 'rdma-port', options=('-3', '--json')))
        if configured.get('rdma-port') != str(RDMA_PORT) or not check_topology(0, expected):
            raise RuntimeError('RDMA port or topology did not roll back')
        if cli(RDMA_PORT, 'PING', options=('--rdma',)) != 'PONG':
            raise RuntimeError('RDMA listener did not recover after rollback')
        cli(ports[2], 'CONFIG', 'SET', 'rdma-port', '0')
        wait_topology(0, (RDMA_PORT, None, None))
        wait_topology(2, (RDMA_PORT, None, None))
        print('Valkey Over RDMA cluster rollout, separate bind IP and port rollback [OK]')
        return 0
    except (RuntimeError, ValueError, subprocess.SubprocessError) as err:
        print('Valkey Over RDMA cluster rollout and port rollback [FAILED]: {}'.format(err))
        for _, logfile, logpath in servers:
            logfile.flush()
            print_server_log(logpath, 'cluster rollout')
        return 1
    finally:
        for server in servers:
            stop_server(server)


def test_rdma(ipaddr):
    valkeydir = os.path.dirname(os.path.abspath(__file__)) + "/../.."
    tmpdir = valkeydir + "/tests/rdma/tmp"
    subprocess.Popen("mkdir -p " + tmpdir, shell=True).wait()

    svrpath = valkeydir + "/src/valkey-server"
    benchpath = valkeydir + "/src/valkey-benchmark"
    clipath = valkeydir + "/tests/rdma/rdma-test"
    svr = None
    try:
        # Phase 1: basic RDMA CM/verbs smoke (no IO threads), same as upstream.
        svr_log = tmpdir + "/server-rdma-test.log"
        svr = start_server(server_base_cmd(svrpath, tmpdir, ipaddr), svr_log)
        if svr is None:
            return 1

        clicmd = [clipath, "--thread", "4", "-h", ipaddr, "-p", str(RDMA_PORT)]
        retval = run_cmd("rdma-test", clicmd, 60)
        if retval:
            print_server_log(svr_log, "rdma-test")
            return retval
        stop_server(svr)
        svr = None

        # Phase 2: RDMA + IO threads stress via valkey-benchmark (repro path for #3611).
        svr_log = tmpdir + "/server-benchmark.log"
        svrcmd = server_base_cmd(svrpath, tmpdir, ipaddr) + [
            "--io-threads", str(IO_THREADS), "--io-threads-always-active", "yes"]
        svr = start_server(svrcmd, svr_log)
        if svr is None:
            return 1

        benchcmd = [benchpath, "-h", ipaddr, "-p", str(RDMA_PORT), "--rdma", "-q",
                    "-d", "256", "--threads", "16", "-c", "128", "-P", "384",
                    "-n", "200000", "-t", "set,get"]
        print("Valkey Over RDMA valkey-benchmark " + " ".join(benchcmd[1:]))
        retval = run_cmd("valkey-benchmark", benchcmd, BENCH_TIMEOUT)
        if retval:
            print_server_log(svr_log, "valkey-benchmark")
            return retval
        stop_server(svr)
        svr = None
        return test_cluster_rdma_endpoints(svrpath, valkeydir + '/src/valkey-cli', tmpdir, ipaddr)
    finally:
        stop_server(svr)
        subprocess.Popen("rm -rf " + tmpdir, shell=True).wait()


def test_exit(retval, install_rxe):
    # Ignore further interrupts so cleanup (kill server / remove RXE) finishes.
    signal.signal(signal.SIGINT, signal.SIG_IGN)
    signal.signal(signal.SIGTERM, signal.SIG_IGN)

    if install_rxe and not os.geteuid():
        rdma_env_py = os.path.dirname(os.path.abspath(__file__)) + "/rdma_env.py"
        cmd = [rdma_env_py, "-o", "cleanup", "-i", RXE_TEST_NETDEV]
        subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

    sys.stdout.flush()
    sys.stderr.flush()
    os._exit(retval)


def install_signal_handlers():
    def handler(signum, frame):
        signal.signal(signal.SIGINT, signal.SIG_IGN)
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
        raise KeyboardInterrupt

    signal.signal(signal.SIGINT, handler)
    signal.signal(signal.SIGTERM, handler)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(
        description = "Script to test Valkey Over RDMA",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-r", "--install-rxe", action='store_true',
        help="install RXE driver and setup RXE device")
    args = parser.parse_args()
    install_signal_handlers()

    retval = 1
    try:
        if args.install_rxe:
            if os.geteuid():
                print("--install-rxe/-r must be root privileged")
                test_exit(1, False)

            rdma_env_py = os.path.dirname(os.path.abspath(__file__)) + "/rdma_env.py"
            cmd = [rdma_env_py, "-o", "setup", "-d", "rxe"]
            if subprocess.call(cmd):
                print("Valkey Over RDMA setup RXE [FAILED]")
                test_exit(1, args.install_rxe)

        retval = build_program()
        if retval:
            test_exit(retval, args.install_rxe)

        ipaddr = find_rdma_dev(args.install_rxe)
        if ipaddr is None:
            print("Valkey Over RDMA test detect existing RDMA device [FAILED]")
            retval = 1
        else:
            retval = test_rdma(ipaddr)
            if not retval:
                print("Valkey Over RDMA test over " + ipaddr + " [OK]")
    except KeyboardInterrupt:
        print("\nValkey Over RDMA test interrupted [FAILED]")
        retval = 1
    finally:
        test_exit(retval, args.install_rxe)
