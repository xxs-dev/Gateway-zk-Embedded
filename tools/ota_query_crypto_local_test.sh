#!/usr/bin/env bash
set -euo pipefail

if [ "$#" -ne 1 ]; then
    echo 'usage: ota_query_crypto_local_test.sh NATIVE_TEST_BINARY' >&2
    exit 2
fi
test -x "$1"
umask 077
root=$(mktemp -d "${TMPDIR:-/tmp}/ota-m3-local-query-crypto-XXXXXX")
trap 'rm -rf -- "$root"' EXIT
nonce=$(printf '%064d' 0 | tr 0 b)
artifact=$(printf '%064d' 0 | tr 0 a)
candidate=$(printf '%064d' 0 | tr 0 c)
printf 'edge-original-job-query-request-v1\njobId=JOB_1\nmachineCode=GW_TEST\nnonce=%s\nversion=2.0.0\nartifactSha256=%s\nartifactSize=13\ncandidateSha256=%s\nissuedAtMs=1700000000000\nexpiresAtMs=1700000060000\n' \
    "$nonce" "$artifact" "$candidate" >"$root/descriptor"
printf 'edge-original-full-job-query-request-v1\njobId=QUERY_JOB\nmachineCode=GW_QUERY\nnonce=%s\npackageType=full\nversion=2.0.0\nartifactSha256=%s\nartifactSize=13\nissuedAtMs=1700000000000\nexpiresAtMs=1700000060000\n' \
    "$nonce" "$artifact" >"$root/full-descriptor"
printf 'edge-original-job-query-response-v1\njobId=JOB_1\nmachineCode=GW_TEST\nnonce=%s\noutcome=HEALTHY_APPLIED\noccurrenceId=aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee\nversion=2.0.0\nartifactSha256=%s\nartifactSize=13\ncandidateSha256=%s\ntransaction=OTA_%s\nintentSha256=%s\nhealthSha256=%s\nhealthTs=1700000001000\n' \
    "$nonce" "$artifact" "$candidate" "$(printf '%032d' 0 | tr 0 d)" "$(printf '%064d' 0 | tr 0 e)" "$(printf '%064d' 0 | tr 0 f)" >"$root/response"

for bits in 2048 3072; do
    for role in platform device; do
        openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:$bits -out "$root/$role-private.pem" 2>/dev/null
        openssl pkey -in "$root/$role-private.pem" -pubout -out "$root/$role-public.pem"
    done
    for prefix in '' full-; do
        openssl dgst -sha256 -sign "$root/platform-private.pem" "$root/${prefix}descriptor" \
            | openssl base64 -A >"$root/${prefix}signature"
    done
    "$1" "$root/platform-public.pem" "$root/device-private.pem" "$root/signature" \
        | openssl base64 -d -A >"$root/reply.sig"
    openssl dgst -sha256 -verify "$root/device-public.pem" -signature "$root/reply.sig" "$root/response"
    "$1" --full "$root/platform-public.pem" "$root/device-private.pem" "$root/full-signature" >"$root/full-reply"
    echo "RSA-$bits query and full query passed"
done

openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:1024 -out "$root/weak.pem" 2>/dev/null
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:prime256v1 -out "$root/ec.pem"
openssl genpkey -algorithm RSA-PSS -pkeyopt rsa_keygen_bits:2048 -out "$root/pss.pem" 2>/dev/null
for key in weak ec pss; do
    openssl pkey -in "$root/$key.pem" -pubout -out "$root/$key-public.pem"
    "$1" --reject-key public "$root/$key-public.pem"
    "$1" --reject-key private "$root/$key.pem"
done
openssl rand -hex 32 | openssl pkcs8 -topk8 -in "$root/device-private.pem" -passout stdin -out "$root/encrypted.pem"
openssl pkcs8 -nocrypt -traditional -in "$root/device-private.pem" -out "$root/traditional.pem"
grep -qx -- '-----BEGIN ENCRYPTED PRIVATE KEY-----' "$root/encrypted.pem"
grep -qx -- '-----BEGIN RSA PRIVATE KEY-----' "$root/traditional.pem"
"$1" --reject-key private "$root/encrypted.pem"
"$1" --reject-key private "$root/traditional.pem"
ln "$root/device-private.pem" "$root/hardlink.pem"
"$1" --reject-private-key "$root/hardlink.pem"
echo 'Key rejection checks passed'
