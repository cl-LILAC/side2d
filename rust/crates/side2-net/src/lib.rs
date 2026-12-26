//! Raw Linux `epoll` reactor, UDS IPC daemon server, MCP/Prompt V2, `side2.v2` WebSocket/WSS,
//! and detached `side2d hold` holders.

pub mod activity_srv;
mod background;
pub mod exec_shell;
pub mod fleet;
pub mod holder;
pub mod loop_stats;
pub mod mcp;
mod mcp_edits;
mod mcp_workspace;
pub mod mesh_server;
pub mod server;
mod transcript_blocks;
mod transcript_lookup;
pub mod unix_io;
pub mod ws_framing;
pub mod ws_v2;
pub mod ws_v2_dispatch;
pub mod ws_v2_mesh;

pub use activity_srv::ActivityServer;
pub use exec_shell::{exec_shell_argv, run_exec_shell_main, unwrap_exec_shell_argv};
pub use fleet::{FleetAction, FleetMesh};
pub use holder::{run_holder_main, HeldTerminal};
pub use mesh_server::*;
pub use server::{run_daemon_main, DaemonConfig, DaemonServer};
