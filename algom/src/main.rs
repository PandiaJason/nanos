use axum::{
    Json, Router,
    body::Body,
    extract::State,
    http::{HeaderName, HeaderValue, Method, Request, StatusCode, header},
    middleware::{self, Next},
    response::{IntoResponse, Response},
    routing::{get, post},
};
use futures_util::stream;
use nanos::{llm::LlmEngine, manifest::ModelConfig};
use serde::Deserialize;
use serde_json::json;
use std::{
    convert::Infallible,
    env,
    path::{Path, PathBuf},
    sync::{Arc, mpsc as std_mpsc},
};
use tokio::sync::{Semaphore, mpsc};
use tower_http::cors::CorsLayer;

const MODEL: &str = "qwen2.5-coder:1.5b";
#[cfg(target_os = "macos")]
const CONTEXT_WINDOW: u32 = 16384;
#[cfg(not(target_os = "macos"))]
const CONTEXT_WINDOW: u32 = 8192;
struct AppState {
    engine: LlmEngine,
    slot: Arc<Semaphore>,
    waiting: Arc<Semaphore>,
}
#[derive(Deserialize)]
struct Message {
    role: String,
    content: String,
}
#[derive(Deserialize, Default)]
struct ChatOptions {
    num_predict: Option<i64>,
}
#[derive(Deserialize)]
struct Chat {
    model: String,
    messages: Vec<Message>,
    #[serde(default)]
    stream: bool,
    format: Option<serde_json::Value>,
    options: Option<ChatOptions>,
}

async fn tags() -> Json<serde_json::Value> {
    Json(json!({"models": [{"name": MODEL}]}))
}
async fn chat(State(state): State<Arc<AppState>>, Json(body): Json<Chat>) -> Response {
    if body.model != MODEL
        || body.messages.len() > 100
        || body.messages.iter().any(|m| {
            m.content.len() > 100_000 || !["system", "user", "assistant"].contains(&m.role.as_str())
        })
    {
        return (StatusCode::BAD_REQUEST, "Invalid model or messages").into_response();
    }
    let Ok(waiting) = state.waiting.clone().try_acquire_owned() else {
        return (StatusCode::TOO_MANY_REQUESTS, "Model is busy").into_response();
    };
    let Ok(permit) = state.slot.clone().acquire_owned().await else {
        return (StatusCode::SERVICE_UNAVAILABLE, "Model is unavailable").into_response();
    };
    drop(waiting);
    let mut prompt = String::new();
    for message in &body.messages {
        prompt.push_str(&format!(
            "<|im_start|>{}\n{}<|im_end|>\n",
            message.role, message.content
        ));
    }
    if body.format.is_some() {
        prompt.push_str("<|im_start|>user\nReturn valid JSON now with keys \"code\" (complete function signature and full body) and \"explanation\" (one concise paragraph). Do not output a stub.\n<|im_end|>\n");
    }
    prompt.push_str("<|im_start|>assistant\n");
    let engine = state.clone();
    let structured = body.format.is_some();
    let max_tokens = body
        .options
        .as_ref()
        .and_then(|o| o.num_predict)
        .filter(|&n| n > 0)
        .map(|n| n as usize);

    if body.stream && !structured {
        let (tx, rx) = mpsc::unbounded_channel::<String>();
        let (std_tx, std_rx) = std_mpsc::channel::<String>();
        let forward_tx = tx.clone();
        let forward_handle = std::thread::spawn(move || {
            while let Ok(piece) = std_rx.recv() {
                let line = format!(
                    "{}\n",
                    json!({"model": MODEL, "message": {"role": "assistant", "content": piece}, "done": false})
                );
                if forward_tx.send(line).is_err() {
                    break;
                }
            }
        });
        tokio::task::spawn_blocking(move || {
            let _permit = permit;
            let res = engine.engine.infer_with_options(&prompt, false, max_tokens, Some(std_tx));
            let _ = forward_handle.join();
            match res {
                Ok(reply) if reply.stop_reason != "error" => {
                    let done_line = format!(
                        "{}\n",
                        json!({"model": MODEL, "message": {"role": "assistant", "content": ""}, "done": true, "done_reason": reply.stop_reason, "eval_count": reply.gen_tokens, "prompt_eval_count": reply.prompt_tokens})
                    );
                    let _ = tx.send(done_line);
                }
                _ => {
                    let err_line = format!(
                        "{}\n",
                        json!({"error": "Model generation failed", "done": true})
                    );
                    let _ = tx.send(err_line);
                }
            }
        });
        let body_stream = stream::unfold(rx, |mut rx| async move {
            rx.recv()
                .await
                .map(|chunk| (Ok::<String, Infallible>(chunk), rx))
        });
        return (
            [(header::CONTENT_TYPE, "application/x-ndjson")],
            Body::from_stream(body_stream),
        )
            .into_response();
    }

    let result = tokio::task::spawn_blocking(move || {
        let _permit = permit;
        engine
            .engine
            .infer_with_options(&prompt, structured, max_tokens, None)
    })
    .await;
    match result {
        Ok(Ok(reply)) => {
            if reply.stop_reason == "error" {
                return (StatusCode::SERVICE_UNAVAILABLE, "Model generation failed")
                    .into_response();
            }
            let reason = reply.stop_reason;
            let response = json!({"model": MODEL, "message": {"role": "assistant", "content": reply.response}, "done": true, "done_reason": reason, "eval_count": reply.gen_tokens, "prompt_eval_count": reply.prompt_tokens});
            if body.stream {
                (
                    [(header::CONTENT_TYPE, "application/x-ndjson")],
                    format!("{}\n", response),
                )
                    .into_response()
            } else {
                Json(response).into_response()
            }
        }
        _ => (StatusCode::SERVICE_UNAVAILABLE, "Model inference failed").into_response(),
    }
}

async fn allow_private_network(req: Request<Body>, next: Next) -> Response {
    let requested_pna = req.headers().contains_key("access-control-request-private-network");
    let mut res = next.run(req).await;
    if requested_pna {
        res.headers_mut().insert(
            HeaderName::from_static("access-control-allow-private-network"),
            HeaderValue::from_static("true"),
        );
    }
    res
}

#[tokio::main]
async fn main() -> anyhow::Result<()> {
    let model_path = env::args().nth(1).map(PathBuf::from).unwrap_or_else(|| {
        let directory = env::var_os("NANOS_MODEL_DIR")
            .map(PathBuf::from)
            .unwrap_or_else(|| {
                env::var_os("HOME")
                    .or_else(|| env::var_os("USERPROFILE"))
                    .map(PathBuf::from)
                    .unwrap_or_else(|| PathBuf::from("."))
                    .join(".nanos")
                    .join("models")
            });
        directory.join("qwen2.5-coder-1.5b-instruct-q4_k_m.gguf")
    });
    anyhow::ensure!(Path::new(&model_path).is_file(), "Model file not found");
    let engine = LlmEngine::new(&ModelConfig {
        path: Some(model_path.to_string_lossy().into_owned()),
        context_window: CONTEXT_WINDOW,
        provider: Some("nanos-llama".into()),
        api_url: None,
        api_key: None,
        model_name: None,
    })?;
    let mut origins = vec![
        HeaderValue::from_static("http://localhost:3000"),
        HeaderValue::from_static("http://127.0.0.1:3000"),
        HeaderValue::from_static("https://algoskills.in"),
        HeaderValue::from_static("https://www.algoskills.in"),
        HeaderValue::from_static("https://algo-by-jason.vercel.app"),
    ];
    if let Ok(extra) = env::var("ALGO_ALLOW_ORIGIN") {
        if let Ok(parsed) = HeaderValue::from_str(extra.trim()) {
            origins.push(parsed);
        }
    }
    let cors = CorsLayer::new()
        .allow_origin(origins)
        .allow_methods([Method::GET, Method::POST])
        .allow_headers([header::CONTENT_TYPE]);
    let app = Router::new()
        .route("/api/tags", get(tags))
        .route("/api/chat", post(chat))
        .layer(cors)
        .layer(middleware::from_fn(allow_private_network))
        .with_state(Arc::new(AppState {
            engine,
            slot: Arc::new(Semaphore::new(1)),
            waiting: Arc::new(Semaphore::new(4)),
        }));
    let listener = tokio::net::TcpListener::bind("127.0.0.1:11435").await?;
    println!("Experimental nanos bridge listening on http://127.0.0.1:11435");
    axum::serve(listener, app).await?;
    Ok(())
}
