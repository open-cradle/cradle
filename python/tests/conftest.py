import os
import signal
import subprocess
import time

import pytest
import websocket  # type: ignore

import cradle


# Also in config.yml
SERVER_URL = "ws://localhost:41071"


def server_is_running():
    try:
        conn = websocket.create_connection(SERVER_URL, timeout=2)
    except (ConnectionRefusedError, OSError):
        return False
    else:
        conn.close()
        return True


def start_servers():
    deploy_dir = os.environ["CRADLE_DEPLOY_DIR"]
    executables = [
        deploy_dir + '/websocket_server',
        # websocket_server will start rpclib_server when needed.
        # Doing it here would require testing for a successful ping-pong.
        # deploy_dir + '/rpclib_server',
    ]
    # Write the server output to a log file, not to the pytest output.
    # A server child (rpclib_server) can continue to run after the test
    # session. If it holds the ctest pipe, ctest does not stop.
    log_path = os.path.join(deploy_dir, 'integration_servers.log')
    print(f"Integration server output: {log_path}")
    procs = []
    with open(log_path, 'w') as log_file:
        for executable in executables:
            procs.append(subprocess.Popen(
                [executable], cwd=deploy_dir,
                stdout=log_file, stderr=subprocess.STDOUT))
    return procs


STOP_TIMEOUT = 10.0


def read_stat_fields(pid):
    """
    Return the fields of /proc/<pid>/stat that follow the comm field.
    The first field is the state, the second field is the ppid.
    """
    with open(f'/proc/{pid}/stat') as f:
        stat = f.read()
    # The comm field is in parentheses and can contain spaces.
    return stat[stat.rfind(')') + 2:].split()


def child_pids(pid):
    """
    Return the PIDs of the direct children of a process.
    Read /proc. If /proc is not available, return an empty list.
    """
    children = []
    try:
        entries = os.listdir('/proc')
    except OSError:
        return children
    for entry in entries:
        if not entry.isdigit():
            continue
        try:
            fields = read_stat_fields(entry)
        except OSError:
            continue
        if len(fields) > 1 and int(fields[1]) == pid:
            children.append(int(entry))
    return children


def pid_is_gone(pid):
    """
    Return True if the process does not exist or is a zombie.
    """
    try:
        return read_stat_fields(pid)[0] == 'Z'
    except FileNotFoundError:
        return True
    except OSError:
        pass
    # No /proc: use signal 0 to find if the process exists.
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return True
    return False


def stop_pid(pid):
    """
    Send SIGTERM to a process. If it does not stop in STOP_TIMEOUT
    seconds, send SIGKILL.
    """
    try:
        os.kill(pid, signal.SIGTERM)
        deadline = time.monotonic() + STOP_TIMEOUT
        while not pid_is_gone(pid):
            if time.monotonic() > deadline:
                os.kill(pid, signal.SIGKILL)
                return
            time.sleep(0.1)
    except ProcessLookupError:
        pass


def stop_servers(procs):
    for proc in procs:
        # Record the children (for example rpclib_server) before the
        # parent stops. After that, the children have a different parent.
        children = child_pids(proc.pid)
        proc.terminate()
        try:
            proc.wait(timeout=STOP_TIMEOUT)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        for child in children:
            stop_pid(child)


def wait_until_servers_running():
    """
    Attempt to connect to a WebSocket server, retrying for a brief period if it
    doesn't initially work.
    """
    # websocket_server starts rpclib_server before it accepts connections.
    # This can take some seconds.
    deadline = time.monotonic() + 30
    while True:
        try:
            return websocket.create_connection(SERVER_URL, timeout=2)
        except (ConnectionRefusedError, OSError):
            if time.monotonic() > deadline:
                raise
            time.sleep(0.01)


@pytest.fixture(scope='session')
def server():
    procs = []
    if not server_is_running():
        procs = start_servers()
        try:
            wait_until_servers_running()
        except BaseException:
            # The teardown does not run if the setup fails.
            stop_servers(procs)
            raise

    yield

    stop_servers(procs)


@pytest.fixture(scope='session')
def session(server):
    return cradle.Session()
