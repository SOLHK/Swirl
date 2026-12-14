//! Strict encrypted DNS. Explicit IP bootstrap and separate authentication name
//! prevent implicit OS bootstrap and plaintext fallback. DoT reuses one stream;
//! explicit DoH reuses one bounded HTTP/1.1 session per lookup without a global pool.
#[path = "doh.rs"]
mod doh;
use crate::wire::{self, Answer, MAX_PACKET, Resolution, Response};
use std::collections::HashSet;
use swirl_subscription::{DnsQueryFamily, DnsTlsServer};
use swirl_transport::{BoxStream, secure};
use tokio::{
    io::{AsyncReadExt, AsyncWriteExt},
    time::{Duration, timeout},
};

type Result<T> = std::result::Result<T, &'static str>;

async fn exchange(stream: &mut BoxStream, host: &str, kind: u16) -> Result<Answer> {
    let request = wire::query(host, kind)?;
    stream
        .write_all(&(request.len() as u16).to_be_bytes())
        .await
        .map_err(|_| "DnsTlsWrite")?;
    stream
        .write_all(&request)
        .await
        .map_err(|_| "DnsTlsWrite")?;
    stream.flush().await.map_err(|_| "DnsTlsWrite")?;
    let size = stream.read_u16().await.map_err(|_| "DnsTlsRead")? as usize;
    if !(12..=MAX_PACKET).contains(&size) {
        return Err("DnsTlsSize");
    }
    let mut data = vec![0; size];
    stream
        .read_exact(&mut data)
        .await
        .map_err(|_| "DnsTlsRead")?;
    match wire::parse(&data, &request, host, kind)? {
        Response::Answer(answer) => Ok(answer),
        Response::Truncated => Err("DnsTlsTruncated"),
    }
}

async fn family(stream: &mut BoxStream, host: &str, kind: u16) -> Result<Answer> {
    let mut current = host.to_owned();
    let mut seen = HashSet::new();
    let mut ttl = 300;
    for _ in 0..8 {
        if !seen.insert(current.clone()) {
            return Err("DnsAliasLoop");
        }
        let mut answer = exchange(stream, &current, kind).await?;
        ttl = ttl.min(answer.ttl);
        if let Some(alias) = answer.alias {
            current = alias;
        } else {
            answer.ttl = ttl;
            return Ok(answer);
        }
    }
    Err("DnsAliasDepth")
}

async fn lookup(
    server: &DnsTlsServer,
    host: &str,
    query_family: DnsQueryFamily,
) -> Result<Resolution> {
    lookup_with_transport(server, host, query_family, &crate::DirectQueryTransport).await
}
async fn lookup_with_transport(
    server: &DnsTlsServer,
    host: &str,
    query_family: DnsQueryFamily,
    transport: &dyn crate::QueryTransport,
) -> Result<Resolution> {
    if server.https_path.is_some() {
        return doh::lookup_with_transport(server, host, query_family, transport).await;
    }
    let tcp = transport
        .connect(server.address)
        .await
        .map_err(|error| match error {
            "DnsEndpointForbidden" => "DnsEndpointForbidden",
            _ => "DnsTlsConnect",
        })?;
    let mut stream = secure(tcp, &server.tls).await.map_err(|e| match e {
        "TlsTrustAnchor" => "DnsTlsTrustAnchor",
        "TlsServerName" => "DnsTlsServerName",
        _ => "DnsTlsVerificationOrHandshake",
    })?;
    let a = family(&mut stream, host, 1).await?;
    let result = match query_family {
        DnsQueryFamily::Ipv4Only => wire::single(a),
        DnsQueryFamily::Dual => wire::combine(Ok(a), family(&mut stream, host, 28).await),
    };
    let _ = timeout(Duration::from_millis(100), stream.shutdown()).await;
    result
}

pub(super) async fn resolve_with_transport(
    servers: &[DnsTlsServer],
    host: &str,
    query_family: DnsQueryFamily,
    transport: &dyn crate::QueryTransport,
) -> Result<Resolution> {
    let mut error = "DnsNoServers";
    for server in servers {
        match timeout(
            Duration::from_millis(3600),
            lookup_with_transport(server, host, query_family, transport),
        )
        .await
        .unwrap_or(Err("DnsTlsTimeout"))
        {
            Ok(answer) => return Ok(answer),
            Err("DnsEndpointForbidden") => return Err("DnsEndpointForbidden"),
            Err(code) => error = code,
        }
    }
    Err(error)
}

pub(super) async fn resolve(
    servers: &[DnsTlsServer],
    host: &str,
    query_family: DnsQueryFamily,
) -> Result<Resolution> {
    let mut error = "DnsNoServers";
    for server in servers {
        // Resolver owns an outer execution budget so each configured server can
        // complete or fail over cleanly across A/AAAA/CNAME exchanges.
        let result = timeout(
            Duration::from_millis(2000),
            lookup(server, host, query_family),
        )
        .await
        .unwrap_or(Err("DnsTlsTimeout"));
        match result {
            Ok(answer) => return Ok(answer),
            Err(e) => error = e,
        }
    }
    Err(error)
}
