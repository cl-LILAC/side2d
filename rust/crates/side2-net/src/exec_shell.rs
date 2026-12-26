//! Built-in `side2d exec-shell -- <cmd> [args...]` wrapper.
//!
//! Runs `<cmd> [args...]` directly via `execvp` in the PTY's foreground process
//! group (avoiding shell startup races and cross-shell quoting bugs across
//! `glish`, `fish`, and POSIX shells). When the command exits for any reason,
//! restores terminal line discipline, emits an OSC 7501 return-to-shell marker,
//! and `exec`s the user's interactive `$SHELL` in-place so the pane stays alive
//! and recoverable.

use std::ffi::CString;
use std::io::Write;

use side2_core::self_exe_path;

pub const EXEC_SHELL_SUBCMD: &str = "exec-shell";
pub const EXEC_SHELL_RETURN_OSC: &[u8] =
    b"\x1b]7501;state=unknown;source=exec-shell;detail=returned_to_shell\x07";

/// Build an argv that runs `cmd` via `side2d exec-shell -- <cmd...>` and drops
/// into `$SHELL` when `cmd` exits. Returns an empty vec when `cmd` is empty so
/// callers fall straight through to `$SHELL`.
pub fn exec_shell_argv(cmd: &[String]) -> Vec<String> {
    if cmd.is_empty() {
        return Vec::new();
    }
    if is_exec_shell_argv(cmd) {
        return cmd.to_vec();
    }
    let exe = self_exe_path().to_string_lossy().into_owned();
    let mut out = Vec::with_capacity(cmd.len() + 3);
    out.push(exe);
    out.push(EXEC_SHELL_SUBCMD.into());
    out.push("--".into());
    out.extend(cmd.iter().cloned());
    out
}

pub fn is_exec_shell_argv(argv: &[String]) -> bool {
    argv.len() >= 4 && argv[1] == EXEC_SHELL_SUBCMD && argv[2] == "--"
}

/// Return the inner command slice if `argv` is an `exec-shell -- ...` wrapper,
/// otherwise return `argv` unchanged.
pub fn unwrap_exec_shell_argv(argv: &[String]) -> &[String] {
    if is_exec_shell_argv(argv) {
        &argv[3..]
    } else {
        argv
    }
}

fn interactive_shell() -> String {
    std::env::var("SHELL")
        .ok()
        .filter(|s| !s.is_empty())
        .unwrap_or_else(|| "/bin/sh".into())
}

fn set_wrapper_signals(handler: libc::sighandler_t) {
    unsafe {
        for sig in [
            libc::SIGINT,
            libc::SIGQUIT,
            libc::SIGTSTP,
            libc::SIGTTIN,
            libc::SIGTTOU,
        ] {
            libc::signal(sig, handler);
        }
    }
}

fn run_initial_command(cmd: &[String]) {
    let Ok(c_args) = cmd
        .iter()
        .map(|s| CString::new(s.as_str()))
        .collect::<Result<Vec<_>, _>>()
    else {
        let _ = writeln!(std::io::stderr(), "[side2d: invalid command argument]");
        return;
    };
    let mut ptrs: Vec<*const libc::c_char> = c_args.iter().map(|s| s.as_ptr()).collect();
    ptrs.push(std::ptr::null());

    let is_tty = unsafe { libc::isatty(libc::STDIN_FILENO) == 1 };
    let mut saved_termios: libc::termios = unsafe { std::mem::zeroed() };
    let have_termios =
        is_tty && unsafe { libc::tcgetattr(libc::STDIN_FILENO, &mut saved_termios) == 0 };

    set_wrapper_signals(libc::SIG_IGN);

    let parent_pid = unsafe { libc::getpid() };
    let child = unsafe { libc::fork() };
    if child < 0 {
        set_wrapper_signals(libc::SIG_DFL);
        let err = std::io::Error::last_os_error();
        let _ = writeln!(std::io::stderr(), "[side2d: fork failed: {err}]");
        return;
    }

    if child == 0 {
        unsafe {
            let _ = libc::setpgid(0, 0);
            if libc::prctl(libc::PR_SET_PDEATHSIG, libc::SIGHUP) < 0
                || libc::getppid() != parent_pid
            {
                libc::_exit(126);
            }
            set_wrapper_signals(libc::SIG_DFL);
            libc::signal(libc::SIGPIPE, libc::SIG_DFL);
            libc::execvp(ptrs[0], ptrs.as_ptr());
            let err = std::io::Error::last_os_error();
            let msg = format!("[side2d: failed to exec {}: {err}]\r\n", cmd[0]);
            let _ = libc::write(
                libc::STDERR_FILENO,
                msg.as_ptr().cast(),
                msg.len(),
            );
            libc::_exit(127);
        }
    }

    unsafe {
        let _ = libc::setpgid(child, child);
        if is_tty {
            let _ = libc::tcsetpgrp(libc::STDIN_FILENO, child);
        }
    }

    let mut status: libc::c_int = 0;
    loop {
        let rc = unsafe { libc::waitpid(child, &mut status, 0) };
        if rc >= 0 {
            break;
        }
        if std::io::Error::last_os_error().raw_os_error() != Some(libc::EINTR) {
            break;
        }
    }

    unsafe {
        if is_tty {
            let _ = libc::tcsetpgrp(libc::STDIN_FILENO, libc::getpgrp());
            if have_termios {
                let _ = libc::tcsetattr(libc::STDIN_FILENO, libc::TCSANOW, &saved_termios);
            }
        }
    }

    let prog = cmd[0].rsplit('/').next().unwrap_or(&cmd[0]);
    if libc::WIFEXITED(status) {
        let code = libc::WEXITSTATUS(status);
        if code != 0 {
            let _ = write!(
                std::io::stderr(),
                "\r\n[side2d: {prog} exited with status {code}]\r\n"
            );
            let _ = std::io::stderr().flush();
        }
    } else if libc::WIFSIGNALED(status) {
        let sig = libc::WTERMSIG(status);
        let _ = write!(
            std::io::stderr(),
            "\r\n[side2d: {prog} terminated by signal {sig}]\r\n"
        );
        let _ = std::io::stderr().flush();
    }

    let _ = std::io::stdout().write_all(EXEC_SHELL_RETURN_OSC);
    let _ = std::io::stdout().flush();

    set_wrapper_signals(libc::SIG_DFL);
}

fn exec_shell_in_place(shell: &str) -> ! {
    for candidate in [shell, "/bin/sh"] {
        if let Ok(c_sh) = CString::new(candidate) {
            let ptrs = [c_sh.as_ptr(), std::ptr::null()];
            unsafe {
                // The Rust runtime ignores SIGPIPE and exec preserves that.
                // A shell and its pipelines expect the default action.
                libc::signal(libc::SIGPIPE, libc::SIG_DFL);
                libc::execvp(c_sh.as_ptr(), ptrs.as_ptr());
            }
        }
    }
    unsafe { libc::_exit(127) }
}

pub fn run_exec_shell_main(args: &[String]) -> i32 {
    let cmd = match args.first().map(|s| s.as_str()) {
        Some("--") => &args[1..],
        _ => args,
    };
    if !cmd.is_empty() && !cmd[0].is_empty() {
        run_initial_command(cmd);
    }
    let shell = interactive_shell();
    exec_shell_in_place(&shell);
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn wraps_and_unwraps_idempotently() {
        assert!(exec_shell_argv(&[]).is_empty());
        let cmd = vec!["codex".into(), "resume".into(), "abc-123".into()];
        let wrapped = exec_shell_argv(&cmd);
        assert!(is_exec_shell_argv(&wrapped));
        assert_eq!(unwrap_exec_shell_argv(&wrapped), cmd.as_slice());
        assert_eq!(exec_shell_argv(&wrapped), wrapped);
        assert_eq!(unwrap_exec_shell_argv(&cmd), cmd.as_slice());
    }
}
