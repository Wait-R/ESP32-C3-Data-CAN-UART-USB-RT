use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::{
    sync::{
        atomic::{AtomicU64, Ordering},
        mpsc::{self, SyncSender},
        Arc, Mutex, Weak,
    },
    thread,
    time::Duration,
};
use tauri::{AppHandle, Emitter, State};
use tiny_http::{Header, Method, Request, Response, Server};

const ADDR: &str = "127.0.0.1:8787";
const MAX_BYTES: usize = 1024 * 1024;
static NEXT: AtomicU64 = AtomicU64::new(1);

#[derive(Deserialize, Serialize, Debug)]
#[serde(deny_unknown_fields)]
struct Call {
    method: String,
    #[serde(default)]
    args: Vec<Value>,
    #[serde(skip_serializing_if = "Option::is_none")]
    target: Option<String>,
}

struct Service {
    server: Arc<Server>,
    // Calls are handled one at a time so device operations stay ordered; a call
    // that times out may still be running when the next call is accepted.
    pending: Option<(String, SyncSender<Value>)>,
}

#[derive(Default, Clone)]
pub struct Bridge(Arc<Mutex<Option<Service>>>);

fn parse_call(bytes: &[u8]) -> Result<Call, &'static str> {
    let call: Call = serde_json::from_slice(bytes)
        .map_err(|_| "请求必须包含 method、可选的 args 数组和 target 字符串")?;
    if call.method.is_empty()
        || call.method.len() > 64
        || !call.method.bytes().all(|b| b.is_ascii_alphanumeric())
    {
        return Err("方法名无效");
    }
    if call
        .target
        .as_deref()
        .is_some_and(|s| s.trim().is_empty() || s.len() > 64)
    {
        return Err("目标端口无效");
    }
    Ok(call)
}

type Issue = (u16, &'static str);

fn route(request: &mut Request) -> Result<Option<Call>, Issue> {
    // No CORS and no requests initiated by web pages, even on localhost.
    let mut host = false;
    let mut json = false;
    for header in request.headers() {
        let value = header.value.as_str().trim();
        if header.field.equiv("Host") {
            if host || !matches!(value, ADDR | "localhost:8787") {
                return Err((403, "仅接受本机请求"));
            }
            host = true;
        } else if header.field.equiv("Origin") || header.field.equiv("Sec-Fetch-Site") {
            return Err((403, "仅接受本机脚本调用"));
        } else if header.field.equiv("Content-Type") {
            json = value
                .split(';')
                .next()
                .is_some_and(|s| s.trim().eq_ignore_ascii_case("application/json"));
        }
    }
    if !host {
        return Err((403, "缺少主机名"));
    }
    match (request.method(), request.url()) {
        (&Method::Get, "/api/ping") => Ok(None),
        (&Method::Get, "/api/methods") => Ok(Some(Call {
            method: "methods".into(),
            args: Vec::new(),
            target: None,
        })),
        (&Method::Post, "/api/call") => {
            if !json {
                return Err((415, "需要 application/json"));
            }
            let len = request.body_length().ok_or((411, "需要 Content-Length"))?;
            if len > MAX_BYTES {
                return Err((413, "单次请求不能超过 1 MiB"));
            }
            let mut bytes = vec![0; len];
            request
                .as_reader()
                .read_exact(&mut bytes)
                .map_err(|_| (400, "请求不完整"))?;
            parse_call(&bytes).map(Some).map_err(|e| (400, e))
        }
        _ => Err((404, "接口不存在")),
    }
}

fn handle(mut request: Request, dispatch: impl FnOnce(Call) -> Result<Value, Issue>) {
    let result = route(&mut request).and_then(|call| match call {
        None => {
            Ok(json!({"ok":true,"service":"c3link-bridge","version":env!("CARGO_PKG_VERSION")}))
        }
        Some(cmd) => dispatch(cmd),
    });
    let (status, body) = match result {
        Ok(value) => (200, value),
        Err((status, error)) => (status, json!({"ok":false,"error":error})),
    };
    let response = Response::from_data(body.to_string().into_bytes())
        .with_status_code(status)
        .with_header(Header::from_bytes("Content-Type", "application/json; charset=utf-8").unwrap())
        .with_header(Header::from_bytes("Cache-Control", "no-store").unwrap());
    let _ = request.respond(response);
}

impl Bridge {
    fn dispatch(&self, server: &Weak<Server>, cmd: Call, app: &AppHandle) -> Result<Value, Issue> {
        let (tx, rx) = mpsc::sync_channel(1);
        let id = NEXT.fetch_add(1, Ordering::Relaxed).to_string();
        {
            let mut state = self.0.lock().map_err(|_| (500, "桥接服务不可用"))?;
            let current = state
                .as_mut()
                .filter(|s| Weak::ptr_eq(server, &Arc::downgrade(&s.server)))
                .ok_or((503, "桥接已关闭"))?;
            current.pending = Some((id.clone(), tx));
            app.emit(
                "c3-call",
                json!({"id":id,"method":cmd.method,"args":cmd.args,"target":cmd.target}),
            )
            .map_err(|_| (503, "无法联系桌面应用"))?;
        }
        let result = rx.recv_timeout(Duration::from_secs(15));
        match result {
            Ok(value) => Ok(value),
            Err(mpsc::RecvTimeoutError::Disconnected) => Err((503, "桥接已关闭")),
            Err(mpsc::RecvTimeoutError::Timeout) => {
                self.finish(&id, Value::Null);
                Err((504, "桌面应用未在 15 秒内响应，操作可能仍在进行"))
            }
        }
    }

    fn finish(&self, id: &str, value: Value) {
        if let Ok(mut state) = self.0.lock() {
            if let Some(s) = state.as_mut() {
                if s.pending.as_ref().is_some_and(|(key, _)| key == id) {
                    if let Some((_, reply)) = s.pending.take() {
                        let _ = reply.send(value);
                    }
                }
            }
        }
    }

    fn stop(&self) {
        if let Ok(mut state) = self.0.lock() {
            if let Some(s) = state.take() {
                s.server.unblock();
            }
        }
    }
}

#[tauri::command]
pub fn bridge_start(app: AppHandle, bridge: State<'_, Bridge>) -> Result<String, String> {
    let url = format!("http://{ADDR}");
    let mut state = bridge.0.lock().map_err(|e| e.to_string())?;
    if state.is_some() {
        return Ok(url);
    }
    let server = Arc::new(Server::http(ADDR).map_err(|e| format!("无法监听 {ADDR}，{e}"))?);
    let listener = Arc::downgrade(&server);
    let owner = bridge.inner().clone();
    let ui = app.clone();
    thread::Builder::new()
        .name("c3link-bridge".into())
        .spawn(move || {
            // Do not keep the listener alive while waiting for a request body or a UI reply.
            while let Some(Ok(req)) = listener.upgrade().map(|s| s.recv()) {
                handle(req, |cmd| owner.dispatch(&listener, cmd, &ui));
            }
        })
        .map_err(|e| e.to_string())?;
    *state = Some(Service {
        server,
        pending: None,
    });
    let _ = app.emit("bridge-state", &url);
    Ok(url)
}

#[tauri::command]
pub fn bridge_status(bridge: State<'_, Bridge>) -> Result<String, String> {
    let state = bridge.0.lock().map_err(|e| e.to_string())?;
    Ok(if state.is_some() {
        format!("http://{ADDR}")
    } else {
        String::new()
    })
}

#[tauri::command]
pub fn bridge_stop(app: AppHandle, bridge: State<'_, Bridge>) {
    bridge.stop();
    let _ = app.emit("bridge-state", "");
}

#[tauri::command]
pub fn c3_result(bridge: State<'_, Bridge>, id: String, result: Value) {
    bridge.finish(&id, result);
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::{
        io::{Read, Write},
        net::TcpStream,
    };

    #[test]
    fn only_matching_calls_complete_and_shutdown_cancels_pending() {
        let bridge = Bridge::default();
        let (tx, rx) = mpsc::sync_channel(1);
        let server = Arc::new(Server::http("127.0.0.1:0").unwrap());
        *bridge.0.lock().unwrap() = Some(Service {
            server,
            pending: Some(("1".into(), tx)),
        });
        bridge.finish("0", json!(0));
        assert!(matches!(rx.try_recv(), Err(mpsc::TryRecvError::Empty)));
        bridge.finish("1", json!(1));
        assert_eq!(rx.try_recv().unwrap(), json!(1));
        let (tx, rx) = mpsc::sync_channel(1);
        bridge.0.lock().unwrap().as_mut().unwrap().pending = Some(("2".into(), tx));
        bridge.stop();
        assert!(matches!(
            rx.try_recv(),
            Err(mpsc::TryRecvError::Disconnected)
        ));
    }

    #[test]
    fn preserves_explicit_target_and_type_checks() {
        let c = parse_call(br#"{"method":"send","target":"COM32","args":[[0,255]]}"#).unwrap();
        assert_eq!(c.target.as_deref(), Some("COM32"));
        assert_eq!(c.args, vec![json!([0, 255])]);
        for bad in [
            r#"{"method":"send","targte":"COM32"}"#,
            r#"{"method":"send","target":""}"#,
            r#"{"method":"send","args":"oops"}"#,
            r#"{"method":"a.b"}"#,
        ] {
            assert!(parse_call(bad.as_bytes()).is_err());
        }
    }

    // Real loopback socket with a simulated UI reply. Uses an ephemeral port.
    fn request(http: &str) -> String {
        let server = Server::http("127.0.0.1:0").unwrap();
        let addr = server.server_addr().to_ip().unwrap();
        let worker = thread::spawn(move || {
            let req = server
                .recv_timeout(Duration::from_secs(5))
                .unwrap()
                .unwrap();
            handle(req, |cmd| Ok(json!({"ok":true,"data":cmd.method})));
        });
        let mut stream = TcpStream::connect(addr).unwrap();
        stream
            .set_read_timeout(Some(Duration::from_secs(5)))
            .unwrap();
        stream.write_all(http.as_bytes()).unwrap();
        let mut reply = String::new();
        stream.read_to_string(&mut reply).unwrap();
        worker.join().unwrap();
        reply
    }

    #[test]
    fn end_to_end_http_and_application_dispatch() {
        let body = r#"{"method":"state","target":"SIM-A"}"#;
        let response=request(&format!("POST /api/call HTTP/1.0\r\nHost: {ADDR}\r\nContent-Type: application/json\r\nContent-Length: {}\r\n\r\n{body}",body.len()));
        assert!(response.contains("200 OK"), "{response}");
        assert!(response.contains(r#""data":"state""#));
        assert!(
            request(&format!("GET /api/ping HTTP/1.0\r\nHost: {ADDR}\r\n\r\n"))
                .contains("c3link-bridge")
        );
        assert!(request(&format!(
            "GET /api/methods HTTP/1.0\r\nHost: {ADDR}\r\n\r\n"
        ))
        .contains(r#""data":"methods""#));
        assert!(request(&format!(
            "GET /api/ping HTTP/1.0\r\nHost: {ADDR}\r\nOrigin: http://localhost\r\n\r\n"
        ))
        .contains("403"));
    }
}
