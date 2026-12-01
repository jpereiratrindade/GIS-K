# GIS-K — Guia de Consumo (Consumer Guide)

Este guia descreve como sistemas externos e agentes de IA podem descobrir, autenticar, enviar/registrar artefatos, executar operações geoespaciais e recuperar resultados e manifestos de proveniência do **GIS-K** usando **CLI**, **REST API** ou **MCP**.

---

## 1. Compilação e Instalação

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
cmake --install build --prefix ~/.local
```

## 2. Inicialização do Serviço REST

Por padrão, o GIS-K escuta apenas em `127.0.0.1:8098` e exige autenticação Bearer em todos os endpoints (exceto `/health` e `/ready`).

```bash
gisk serve \
  --host 127.0.0.1 \
  --port 8098 \
  --state-dir /tmp/gisk_state \
  --token-file /tmp/gisk_api.token \
  --allowed-root /caminho/dos/dados \
  --allowed-root /tmp/gisk_state
```

---

## 3. Fluxo Completo via REST API (`curl`)

```bash
TOKEN=$(cat /tmp/gisk_api.token)
BASE="http://127.0.0.1:8098"

# 1. Disponibilidade e prontidão
curl -s "$BASE/health"
curl -s "$BASE/ready"

# 2. Identidade e catálogo de capacidades
curl -s -H "Authorization: Bearer $TOKEN" "$BASE/v1/info"
curl -s -H "Authorization: Bearer $TOKEN" "$BASE/v1/capabilities"
curl -s -H "Authorization: Bearer $TOKEN" "$BASE/v1/capabilities/gisk.polygonize"

# 3. Registrar artefato local autorizado
ART=$(curl -s -X POST -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" \
  -d '{"path":"/caminho/dos/dados/mascara.tif","role":"thematic_mask"}' \
  "$BASE/v1/artifacts")
ART_ID=$(echo "$ART" | python3 -c "import sys,json; print(json.load(sys.stdin)['id'])")

# 4. Solicitar execução assíncrona
JOB=$(curl -s -X POST -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" \
  -d "{\"capability\":\"gisk.polygonize\",\"async\":true,\"input\":{\"input_raster\":\"$ART_ID\",\"exclude_zero\":true}}" \
  "$BASE/v1/jobs")
JOB_ID=$(echo "$JOB" | python3 -c "import sys,json; print(json.load(sys.stdin)['id'])")

# 5. Consultar estado, resultados e manifesto
curl -s -H "Authorization: Bearer $TOKEN" "$BASE/v1/jobs/$JOB_ID"
curl -s -H "Authorization: Bearer $TOKEN" "$BASE/v1/jobs/$JOB_ID/results"
curl -s -H "Authorization: Bearer $TOKEN" "$BASE/v1/jobs/$JOB_ID/manifest"

# 6. Baixar produto gerado
OUT_ID=$(curl -s -H "Authorization: Bearer $TOKEN" "$BASE/v1/jobs/$JOB_ID/results" | \
  python3 -c "import sys,json; print(json.load(sys.stdin)['result']['output_artifact']['id'])")
curl -s -H "Authorization: Bearer $TOKEN" -o saida.gpkg "$BASE/v1/artifacts/$OUT_ID/download"
```

---

## 4. Exemplo em Python (sem dependências externas)

```python
import json, urllib.request

BASE = "http://127.0.0.1:8098"
TOKEN = open("/tmp/gisk_api.token").read().strip()

def req(method, path, body=None):
    headers = {"Authorization": f"Bearer {TOKEN}", "Content-Type": "application/json"}
    data = json.dumps(body).encode() if body is not None else None
    r = urllib.request.Request(f"{BASE}{path}", data=data, headers=headers, method=method)
    with urllib.request.urlopen(r) as resp:
        return json.loads(resp.read().decode())

caps = req("GET", "/v1/capabilities")
print("Capacidades:", [c["id"] for c in caps["capabilities"]])

job = req("POST", "/v1/jobs", {
    "capability": "gisk.inspect_raster",
    "async": False,
    "input": {"path": "/caminho/dos/dados/ortofoto.tif"}
})
print("Estado:", job["state"], "SRS:", job["result"]["srs"].get("authority"))
```

---

## 5. Exemplo via CLI

```bash
gisk catalog
gisk inspect-raster /caminho/dos/dados/ortofoto.tif
gisk classify /caminho/dos/dados/ortofoto.tif /tmp/mascara.tif --method arboreal_exg --exg 0.08
gisk polygonize /tmp/mascara.tif /tmp/poligonos.gpkg --exclude-zero --ortho /caminho/dos/dados/ortofoto.tif --manifest /tmp/manifesto.json
gisk validate-geometry /tmp/poligonos.gpkg
gisk measure /tmp/poligonos.gpkg
gisk export-vector /tmp/poligonos.gpkg /tmp/poligonos.shp --driver "ESRI Shapefile"
```

---

## 6. Exemplo via MCP (stdio e Streamable HTTP)

### Transporte `stdio`

```json
{
  "mcpServers": {
    "gisk": {
      "command": "gisk",
      "args": ["mcp", "--allowed-root", "/caminho/dos/dados", "--allowed-root", "/tmp"]
    }
  }
}
```

### Transporte Streamable HTTP (`POST /mcp`)

```bash
curl -s -X POST -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" \
  -d '{"jsonrpc":"2.0","id":1,"method":"tools/list"}' \
  "$BASE/mcp"
```

---

## 7. Tratamento de Erros

| Código HTTP | Código GIS-K | Significado |
|---|---|---|
| `401` | `UNAUTHORIZED` | Token Bearer ausente ou inválido |
| `403` | `PATH_TRAVERSAL_DENIED` | Caminho fora dos `--allowed-root` autorizados |
| `404` | `FILE_NOT_FOUND` | Artefato, arquivo ou job inexistente |
| `422` | `MISSING_SPATIAL_REFERENCE` / `ALIGNMENT_MISMATCH` | Invariante geoespacial violada |
| `429` | `RESOURCE_LIMIT_EXCEEDED` | Limite de pixels ou fila de jobs excedido |
