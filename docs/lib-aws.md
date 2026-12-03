# Aws — Signature Version 4 + S3

`use Aws;` — pure-cmm implementation of AWS SigV4 request signing, built on the
`Crypto` natives, plus a minimal S3 client (the `s3*` functions below) built on
top of that same signer and `Http.send`. One `use Aws;` covers both; S3 used to
be a separate `S3` class, folded in here so there's a single AWS library.
Verified byte-for-byte against AWS's official `get-vanilla` test vector, and
against known-answer S3 signing vectors.

## Signing functions

### `Aws.uriEncode(s: String, encodeSlash: Bool) -> String`
RFC-3986 percent-encoding as AWS expects (uppercase hex). When `encodeSlash` is
false, `/` is preserved (S3 object-key paths).

### `Aws.canonicalQuery(params: Dict[String,String]) -> String`
Sorted, URI-encoded `k=v&k=v` canonical query string.

### `Aws.signHeaders(req: Dict[String,String], headers: Dict[String,String]) -> Dict[String,String]`
Core signer. `req` carries the scalars; `headers` are the HTTP headers to sign
(must include at least `host` and `x-amz-date`).

`req` keys: `method`, `uri`, `query`, `payloadHash`, `region`, `service`,
`accessKey`, `secretKey`, `amzDate` (`YYYYMMDDTHHMMSSZ`), `dateStamp`
(`YYYYMMDD`).

Returns: `authorization`, `signedHeaders`, `signature`, plus the intermediate
`canonicalRequest` / `stringToSign`.

```cmm
use Aws;
headers = {"host": "example.amazonaws.com"};
headers.set("x-amz-date", "20150830T123600Z");
req = {"method": "GET"};
req.set("uri", "/");            req.set("query", "");
req.set("payloadHash", Crypto.sha256Hex(""));
req.set("region", "us-east-1"); req.set("service", "service");
req.set("accessKey", ak);       req.set("secretKey", sk);
req.set("amzDate", "20150830T123600Z"); req.set("dateStamp", "20150830");
res = Aws.signHeaders(req, headers);
Console.println(res.get("authorization"));
```

Real-time timestamps: `Date.amzDate()` returns the current UTC
`YYYYMMDDTHHMMSSZ`; the date-stamp is its first 8 characters.

## S3

Virtual-hosted-style requests: `https://<bucket>.s3.<region>.amazonaws.com/<key>`.
Authenticated calls need real AWS credentials at runtime.

### High-level (perform the request)

| Call | Returns |
|------|---------|
| `Aws.s3Get(bucket, region, key, ak, sk)` | `Data` `{status, body}` |
| `Aws.s3Put(bucket, region, key, body, ak, sk)` | `Data` `{status, body}` |
| `Aws.s3Delete(bucket, region, key, ak, sk)` | `Data` `{status, body}` |
| `Aws.s3List(bucket, region, prefix, ak, sk)` | `Data` `{status, body}` (ListObjectsV2 XML) |

These fetch the current UTC time via `Date.amzDate()` and sign automatically.

### Lower-level

- `Aws.s3BuildHeaders(bucket, region, method, key, query, body, ak, sk, amzDate, dateStamp) -> Dict` —
  returns `host`, `x-amz-date`, `x-amz-content-sha256`, `authorization`.
- `Aws.s3PresignGet(bucket, region, key, expires, ak, sk, amzDate, dateStamp) -> String` —
  a query-string-signed (SigV4) presigned URL.

```cmm
use Aws;
resp = Aws.s3Get("my-bucket", "us-east-1", "path/to/object.txt", ak, sk);
Console.println(resp.getInt("status"));
Console.println(resp.getStr("body"));

url = Aws.s3PresignGet("my-bucket", "us-east-1", "file.txt", "3600", ak, sk,
                        Date.amzDate(), Date.amzDate().substring(0, 8));
```
