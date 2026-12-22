//! Raw Linux `epoll` reactor, UDS IPC daemon server, MCP/Prompt V2, `side2.v2` WebSocket/WSS,
//! and detached `side2d hold` holders.

pub mod holder;
pub mod mcp;
pub mod server;
pub mod unix_io;
pub mod ws_framing;
pub mod ws_v2;
pub mod ws_v2_dispatch;

pub use holder::{run_holder_main, HeldTerminal};
pub use server::{run_daemon_main, DaemonConfig, DaemonServer};
