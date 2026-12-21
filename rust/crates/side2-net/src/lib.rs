//! Raw Linux `epoll` reactor, UDS IPC daemon server, and detached `side2d hold` holders.

pub mod holder;
pub mod server;
pub mod unix_io;

pub use holder::{run_holder_main, HeldTerminal};
pub use server::{run_daemon_main, DaemonConfig, DaemonServer};
