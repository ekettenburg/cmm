# Production servers, the unified request/response API, and local dev

Building on [Request handling + local dev server](lib-request.md), this covers
what makes a handler **fully portable** across four deployment shapes —
real AWS Lambda, Lambda behind `cmm reload`'s local dev bridge, a standalone
production HTTPS server, and that same production server under `cmm reload`
— with the exact same `handle()`/`main()` code in every case.

## Response library (ergonomic response building)

`use Response;` — the mirror of `Request.*`, building the
`{statusCode, headers, body}` shape `Server.respond`/`Serve.respond`/
`Lambda.success` all expect:

```
Response.json(200, {"ok": true})           // application/json
Response.text(200, "plain text")           // text/plain
Response.html(200, "<h1>hi</h1>")          // text/html
Response.redirect("https://x.example", 302)
Response.withHeaders(200, body, {"x-custom": "v"})   // escape hatch
```

## Server library (the unifying layer)

`use Server;` picks `Lambda.next()`/`success()` vs `Serve.next()`/`respond()`
at runtime by checking whether `AWS_LAMBDA_RUNTIME_API` is set — the same
signal a real Lambda execution environment sets, and the one `cmm reload`'s
Lambda bridge sets locally, so application code never branches on deployment
target:

```
fn worker() {
    while (true) {
        req  = Server.next();
        resp = handle(req);      // your handler: Data -> Data
        Server.respond(resp);
    }
}
```

- `Server.isLambda() -> Bool` — is `AWS_LAMBDA_RUNTIME_API` set?
- `Server.isReloadDev() -> Bool` — is `cmm reload` running this file (it sets
  `CMM_RELOAD=1` on the child before spawning it)?
- `Server.start(devPort) -> Bool` — bind a loopback dev listener; no-ops
  (returns `true`) under Lambda.
- `Server.next() -> Data`, `Server.respond(resp: Data) -> Bool`.

The one-time listen setup in `main()` is necessarily deployment-specific
(Lambda has no listen concept at all) — see `ProductionServer.cmm`'s 3-way
`isLambda()`/`isReloadDev()`/else branch for the pattern.

## Native TLS server + Socket additions

- `Serve.listenAny(port) -> Bool` — like `Serve.listen`, but binds `0.0.0.0`
  (real network-facing) instead of loopback, plain HTTP.
- `Serve.listenTls(port, certChainPem, keyDer) -> Bool` — binds `0.0.0.0` and
  terminates TLS 1.2 on every accepted connection using the given cert chain
  (PEM text, leaf first) and private key (DER, as `Cert.genKeyEc()` produces).
  `Serve.next()`/`Serve.respond()` are transparently TLS-aware once this is
  active — no other code changes.
- `Socket.listenAny(port) -> Socket` — the `0.0.0.0` counterpart to the
  loopback-only `Socket.listen`. Used to build the HTTP->HTTPS redirect
  listener and the ACME HTTP-01 challenge responder entirely in cmm, with no
  new native parsing code.

## Cert: EC key / CSR / JWS primitives

`Cert.*` (EC/P-256 throughout — mbedTLS's key-generation and CSR-writing
support is compiled in for EC only):

- `Cert.genKeyEc() -> String` — a fresh EC private key, raw DER (SEC1).
- `Cert.pubJwk(keyDer) -> Data` — `{kty, crv, x, y}`, `x`/`y` already
  base64url text.
- `Cert.jwsSignEs256(keyDer, signingInput) -> String` — ES256 signature
  (raw 64-byte r‖s, as JWS requires — not ASN.1 DER), base64url-encoded.
- `Cert.csrDer(keyDer, domainsCsv) -> String` — a PKCS#10 CSR, DER-encoded;
  CN = the first domain, SAN = every domain in the comma-separated list.
- `Base64.encodeUrl(data) -> String` / `Crypto.sha256Raw(data) -> String` —
  the base64url and raw-digest primitives JOSE/ACME need alongside these.

## Acme: a built-in ACME v2 (RFC 8555) client

[`examples/Acme.cmm`](../examples/Acme.cmm) implements the HTTP-01 challenge
flow end-to-end using nothing but the primitives above plus `Http.send` (its
existing TLS *client* side) and `Socket.listenAny` for the challenge
responder — no external ACME library, no shelling out to certbot.

```
result = Acme.obtain(domainsCsv, email, storageDir, staging);
// -> {"ok": Bool, "certPem": String, "keyDer": String, "error": String}
```

Caches the account key and issued cert/key under `storageDir` and reuses them
(skipping the network entirely) until within 60 days of the ~90-day validity
window. Verified end-to-end against Let's Encrypt's staging directory
(account creation, order creation, challenge-responder thread lifecycle,
clean shutdown) — the one piece that can't be verified from a dev machine is
the validation server's inbound callback to port 80, which requires the
domain's DNS to actually point at a publicly reachable box.

## Production server example

[`examples/ProductionServer.cmm`](../examples/ProductionServer.cmm): the
production counterpart to `DevServer.cmm` — same `handle()`/`worker()`
shape, facing real ports instead of loopback, with automatic cert
acquisition and an optional HTTP->HTTPS redirect listener. Run it directly
for production; run it under `cmm reload` and it transparently substitutes
`Server.start()` (loopback, plain HTTP, no ACME) for its TLS+ACME startup —
see `Server.isReloadDev()` above.

## `cmm reload` and deployment-shape detection

`cmm reload <file.cmm>` auto-detects **old-style** Lambda handlers (files
that call `Lambda.next()` directly, scanning the entry file's own source —
not its dependencies, so a `Server`-based file using `Lambda.next()` only
indirectly through `Server.cmm` isn't misdetected) and runs them behind a
concurrent local dev bridge (`--port`/`--concurrency`). Every other file,
including a `Server`-based production-server file, just runs normally — for
those, `Server.start()`'s own `isReloadDev()` check is what substitutes dev
behavior, via the `CMM_RELOAD=1` env var `cmm reload` sets on the child.
