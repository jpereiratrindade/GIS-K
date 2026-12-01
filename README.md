# GIS-K — Geographic Information System Kernel

Núcleo de capacidades computacionais geoespaciais em **C++26**, construído sobre bibliotecas consolidadas (**GDAL**, **GEOS**, **PROJ**).

> Simples. Leve. Sempre pronto. Sempre incompleto.

## Visão Geral

O **GIS-K** é um núcleo computacional autônomo para operações de representação, transformação, relacionamento e mensuração geoespacial, projetado para ser compartilhado por sistemas científicos consumidores (como **PARALAXE**, **MORFO** e **GEOPRAXIS**) sem duplicação de implementações.

Consulte o documento constitutivo em [docs/GIS-K-CONST-001.md](docs/GIS-K-CONST-001.md).

## Requisitos

- Compilador C++26 (GCC 16+ ou Clang 22+)
- CMake >= 3.28
- GDAL >= 3.8 (com suporte a GEOS e PROJ)
- OpenSSL (`libcrypto`) para hashes de integridade SHA-256
- `nlohmann_json`
- GoogleTest (`gtest`) para testes automatizados

## Compilação e Testes

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

## Uso da CLI (`gisk`)

```bash
./build/cli/gisk --help
./build/cli/gisk inspect-raster <caminho.tif>
./build/cli/gisk inspect-vector <caminho.gpkg>
./build/cli/gisk polygonize <mascara.tif> <saida.gpkg> [--band 1] [--manifest manifesto.json]
./build/cli/gisk validate-geometry <camada.gpkg>
./build/cli/gisk export-vector <entrada.gpkg> <saida.shp> [--driver "ESRI Shapefile"]
```

## Licença

Este projeto é distribuído sob a licença **GNU General Public License v3.0 (GPL-3.0)** — consulte o arquivo [LICENSE](LICENSE) para detalhes.

