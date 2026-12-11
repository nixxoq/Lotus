use lotus_server::api::{AppState, create_router};
use lotus_server::config::ServerConfig;
use lotus_server::db::Database;
use std::error::Error;
use std::net::SocketAddr;
use tokio::net::TcpListener;
use tokio::signal;
use tracing_subscriber::{layer::SubscriberExt, util::SubscriberInitExt};

#[tokio::main]
async fn main() -> Result<(), Box<dyn Error>> {
    let args: Vec<_> = std::env::args().skip(1).collect();
    if args == ["backup"] {
        tokio::spawn(async {
            shutdown_signal().await;
            lotus_server::operator::cancel_backup();
        });
    }
    if lotus_server::operator::command(&args)? {
        return Ok(());
    }
    tracing_subscriber::registry()
        .with(
            tracing_subscriber::EnvFilter::try_from_default_env()
                .unwrap_or_else(|_| "lotus_server=info,tower_http=info".into()),
        )
        .with(tracing_subscriber::fmt::layer().with_writer(std::io::stderr))
        .init();

    let managed = lotus_server::operator::root();
    let _instance_lock = managed
        .as_deref()
        .map(lotus_server::operator::serving_lock)
        .transpose()?;
    let mut config = ServerConfig::from_env()?;
    tracing::info!(
        bind_address = %config.bind_address,
        db_path = %config.database_path,
        "Starting Lotus synchronization server"
    );

    let db = Database::open(&config.database_path)?;
    if let Some(root) = &managed {
        lotus_server::operator::save_config(root, &config)?;
    }
    let addr: SocketAddr = config.bind_address.parse()?;
    let listener = TcpListener::bind(addr).await?;
    let bound = listener.local_addr()?;
    config.bind_address = bound.to_string();
    let state = AppState::new(db, config);
    let app = create_router(state.clone());
    tracing::info!(%bound, "Server listening");

    axum::serve(
        listener,
        app.into_make_service_with_connect_info::<SocketAddr>(),
    )
    .with_graceful_shutdown(async move {
        shutdown_signal().await;
        state.shutdown();
    })
    .await?;

    tracing::info!("Server shut down gracefully");
    Ok(())
}

async fn shutdown_signal() {
    let ctrl_c = async {
        let _ = signal::ctrl_c().await;
    };

    #[cfg(unix)]
    let terminate = async {
        if let Ok(mut sig) = signal::unix::signal(signal::unix::SignalKind::terminate()) {
            sig.recv().await;
        }
    };

    #[cfg(not(unix))]
    let terminate = std::future::pending::<()>();

    tokio::select! {
        _ = ctrl_c => {},
        _ = terminate => {},
    }
}
