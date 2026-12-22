//! Bounded workers for file I/O. The event loop owns all client and terminal
//! state, so a worker only needs its input and an eventfd to publish a result.
use std::os::fd::{AsRawFd, OwnedFd};
use std::path::PathBuf;
use std::sync::mpsc;

use side2_core::{fetch_image, store_image_upload, MAX_UPLOAD_BYTES};
use side2_proto::{ErrorResponse, Message, Problem, SessionId};

use crate::holder::ReplyTo;
use crate::server::DaemonServer;
use crate::unix_io::signal_eventfd;

pub(crate) struct Worker<J, R> {
    sender: mpsc::SyncSender<J>,
    receiver: mpsc::Receiver<R>,
}

impl<J: Send + 'static, R: Send + 'static> Worker<J, R> {
    pub(crate) fn new(
        name: &str,
        wake: &OwnedFd,
        capacity: usize,
        process: impl Fn(J) -> Option<R> + Send + 'static,
    ) -> Result<Self, Problem> {
        let (sender, jobs) = mpsc::sync_channel(capacity);
        let (results, receiver) = mpsc::channel();
        let wake = wake.try_clone().map_err(|e| Problem::io(e.to_string()))?;
        std::thread::Builder::new()
            .name(name.into())
            .spawn(move || {
                while let Ok(job) = jobs.recv() {
                    if let Some(result) = process(job) {
                        if results.send(result).is_err() {
                            break;
                        }
                        signal_eventfd(wake.as_raw_fd());
                    }
                }
            })
            .map_err(|e| Problem::io(format!("{name} worker: {e}")))?;
        Ok(Self { sender, receiver })
    }

    pub(crate) fn submit(&self, job: J) -> Result<(), Problem> {
        self.sender.try_send(job).map_err(|e| match e {
            mpsc::TrySendError::Full(_) => Problem::limit("worker queue full"),
            mpsc::TrySendError::Disconnected(_) => Problem::io("worker stopped"),
        })
    }

    pub(crate) fn take(&self) -> Option<R> {
        self.receiver.try_recv().ok()
    }
}

const MAX_IMAGES: usize = 4;
struct ImageJob {
    sid: SessionId,
    created: Option<u64>,
    reply: ReplyTo,
    msg: Message,
}

pub(crate) struct ImageQueue {
    pending: usize,
    worker: Worker<ImageJob, ImageJob>,
}

impl ImageQueue {
    pub(crate) fn new(wake: &OwnedFd, state: PathBuf) -> Result<Self, Problem> {
        // One writer keeps reservation and quota checks serialized.
        let worker = Worker::new("image-io", wake, MAX_IMAGES, move |mut job: ImageJob| {
            let result = match job.msg {
                Message::ImageUpload(upload) => {
                    store_image_upload(&state, &upload).map(Message::ImageUploaded)
                }
                Message::ImageFetch(fetch) => fetch_image(&fetch).map(Message::ImageData),
                _ => unreachable!(),
            };
            job.msg = result.unwrap_or_else(|e| {
                Message::ErrorResponse(ErrorResponse {
                    code: e.code,
                    message: e.message,
                })
            });
            Some(job)
        })?;
        Ok(Self { pending: 0, worker })
    }
}

impl DaemonServer {
    pub(crate) fn queue_image(&mut self, reply: ReplyTo, msg: Message) -> Result<(), Problem> {
        let (sid, created) = match &msg {
            Message::ImageUpload(request) => {
                let sid = request.session_id;
                if !self.terminals.get(&sid).is_some_and(|t| t.summary.alive) {
                    return Err(Problem::missing("unknown or exited terminal"));
                }
                if request.png.0.len() > MAX_UPLOAD_BYTES {
                    return Err(Problem::limit("PNG exceeds 2 MiB"));
                }
                (sid, self.probes.get(&sid).map(|p| p.created_ms))
            }
            Message::ImageFetch(_) => (SessionId(0), None),
            _ => return Err(Problem::invalid("expected image request")),
        };
        if self.images.pending >= MAX_IMAGES {
            return Err(Problem::limit("image queue full"));
        }
        self.images.worker.submit(ImageJob {
            sid,
            created,
            reply,
            msg,
        })?;
        self.images.pending += 1;
        Ok(())
    }

    pub(crate) fn poll_images(&mut self) {
        while let Some(ImageJob {
            sid,
            created,
            reply,
            mut msg,
        }) = self.images.worker.take()
        {
            self.images.pending -= 1;
            let live = match &reply {
                ReplyTo::Ipc { fd, cookie, .. } => self.live_ipc_client(*fd, *cookie),
                ReplyTo::WebSocket(ws) => self.ws_v2.client_matches_id(ws.fd, ws.client_id),
                _ => false,
            };
            if let Message::ImageUploaded(file) = &msg {
                if !live
                    || !self.terminals.get(&sid).is_some_and(|t| t.summary.alive)
                    || self.probes.get(&sid).map(|p| p.created_ms) != created
                {
                    let _ = std::fs::remove_file(&file.path);
                    msg = Message::ErrorResponse(ErrorResponse {
                        code: side2_proto::ErrorCode::Missing,
                        message: "terminal changed during upload".into(),
                    });
                }
            }
            if live {
                self.send_rpc_replies(sid, vec![(reply, msg)]);
            }
        }
    }
}
