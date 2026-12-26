#!/usr/bin/env bash
set -euo pipefail

SERVER_IP="${1:?Usage: ./scripts/gen_certs.sh <IP_LOCALE_PC>}"
OUT_DIR="certs"
mkdir -p "$OUT_DIR"

MSYS_NO_PATHCONV=1 openssl req -new -x509 -days 1825 -extensions v3_ca -nodes \
  -keyout "$OUT_DIR/ca.key" -out "$OUT_DIR/ca.crt" \
  -subj "/C=FR/ST=IDF/L=Houilles/O=Vega Engineering/CN=Vega-IoT-Root-CA"

cat > "$OUT_DIR/server_ext.cnf" <<EOT
basicConstraints=CA:FALSE
keyUsage=digitalSignature,keyEncipherment
extendedKeyUsage=serverAuth
subjectAltName=IP:${SERVER_IP},DNS:localhost
EOT

MSYS_NO_PATHCONV=1 openssl req -new -nodes -keyout "$OUT_DIR/server.key" -out "$OUT_DIR/server.csr" \
  -subj "/C=FR/O=Vega Engineering/CN=${SERVER_IP}"
openssl x509 -req -days 825 -in "$OUT_DIR/server.csr" \
  -CA "$OUT_DIR/ca.crt" -CAkey "$OUT_DIR/ca.key" -CAcreateserial \
  -out "$OUT_DIR/server.crt" -extfile "$OUT_DIR/server_ext.cnf"

MSYS_NO_PATHCONV=1 openssl req -new -nodes -keyout "$OUT_DIR/node-01.key" -out "$OUT_DIR/node-01.csr" \
  -subj "/C=FR/O=Vega Engineering/CN=vega-node-01"
openssl x509 -req -days 825 -in "$OUT_DIR/node-01.csr" \
  -CA "$OUT_DIR/ca.crt" -CAkey "$OUT_DIR/ca.key" -CAcreateserial \
  -out "$OUT_DIR/node-01.crt"

MSYS_NO_PATHCONV=1 openssl req -new -nodes -keyout "$OUT_DIR/telegraf.key" -out "$OUT_DIR/telegraf.csr" \
  -subj "/C=FR/O=Vega Engineering/CN=vega-telegraf"
openssl x509 -req -days 825 -in "$OUT_DIR/telegraf.csr" \
  -CA "$OUT_DIR/ca.crt" -CAkey "$OUT_DIR/ca.key" -CAcreateserial \
  -out "$OUT_DIR/telegraf.crt"

cp "$OUT_DIR/ca.crt" "$OUT_DIR/node-01.crt" "$OUT_DIR/node-01.key" firmware/main/certs/
rm -f "$OUT_DIR"/*.csr "$OUT_DIR"/*.cnf
chmod 644 "$OUT_DIR"/*.crt "$OUT_DIR"/*.key

echo "OK - Certificats generes pour IP=${SERVER_IP}"
ls -la "$OUT_DIR" firmware/main/certs
