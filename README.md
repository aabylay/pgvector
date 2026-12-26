# pgvector (Research Fork)

### About this Repo

This repository is a fork of [pgvector](https://github.com/pgvector/pgvector) (based on v1.0.0), not the official upstream release. It is an active research work on predicate pushdown and quantized hot-tier filtered vector search for IVFFlat in Postgres:

- `CREATE INDEX ... INCLUDE (...)` (`IvfIncludeScan`) — per-list included-column chains and vector-page skipping
- [`ivfincrabitq`](#ivfflat-with-rabitq-ivfincrabitq) — `IVFFlat` with `INCLUDE` columns, 1-bit RaBitQ sketches, and lazy exact reranking
- Optional [B-tree pre-filtering](#ivfflat-pre-filtering) (`IvfPrefilterScan`) and experimental residual-distance variants (`ivfincres`, `ivfincres2`, `ivfrqres`)

Interfaces and on-disk layouts are research code under active development.

### pgvector

Open-source vector similarity search for Postgres. Store your vectors with the rest of your data. Supports:

- exact and approximate nearest neighbor search
- single-precision, half-precision, binary, and sparse vectors
- L2 distance, inner product, cosine distance, L1 distance, Hamming distance, and Jaccard distance
- any [language](#languages) with a Postgres client

Plus [ACID](https://en.wikipedia.org/wiki/ACID) compliance, point-in-time recovery, JOINs, and all of the other [great features](https://www.postgresql.org/about/) of Postgres

Have a lot of vectors? Use [quantization](#scaling) or [`ivfincrabitq`](#ivfflat-with-rabitq-ivfincrabitq) to scale

## Installation

### Linux and Mac

Compile and install this research fork from source (supports Postgres 15+)

```sh
cd /tmp
git clone --branch faster-ivf-v1.0 https://github.com/aabylay/pgvector.git
cd pgvector
make
make install # may need sudo
```

See the [installation notes](#installation-notes---linux-and-mac) if you run into issues.

Note: Prebuilt packages below ([Docker](#docker), [Homebrew](#homebrew), [PGXN](#pgxn), [APT](#apt), [Yum](#yum), [pkg](#pkg), [pacman](#pacman), [APK](#apk), [conda-forge](#conda-forge), [Postgres.app](#postgresapp), [hosted providers](#hosted-postgres), and [GitHub Actions](https://github.com/pgvector/setup-pgvector)) install **upstream** `pgvector` and do not include the research extensions in this fork.

### Windows

Ensure [C++ support in Visual Studio](https://learn.microsoft.com/en-us/cpp/build/building-on-the-command-line?view=msvc-170#download-and-install-the-tools) is installed and run `x64 Native Tools Command Prompt for VS [version]` as administrator. Then use `nmake` to build:

```cmd
set "PGROOT=C:\Program Files\PostgreSQL\19"
cd %TEMP%
git clone --branch faster-ivf-v1.0 https://github.com/aabylay/pgvector.git
cd pgvector
nmake /F Makefile.win
nmake /F Makefile.win install
```

See the [installation notes](#installation-notes---windows) if you run into issues.

Note: [Docker](#docker) and [conda-forge](#conda-forge) install **upstream** `pgvector` without the research extensions.

## Getting Started

Enable the extension (do this once in each database where you want to use it)

```tsql
CREATE EXTENSION vector;
```

Create a vector column with 3 dimensions

```sql
CREATE TABLE items (id bigserial PRIMARY KEY, embedding vector(3));
```

Insert vectors

```sql
INSERT INTO items (embedding) VALUES ('[1,2,3]'), ('[4,5,6]');
```

Get the nearest neighbors by L2 distance

```sql
SELECT * FROM items ORDER BY embedding <-> '[3,1,2]' LIMIT 5;
```

Also supports inner product (`<#>`), cosine distance (`<=>`), and L1 distance (`<+>`)

Note: `<#>` returns the negative inner product since Postgres only supports `ASC` order index scans on operators

## Storing

Create a new table with a vector column

```sql
CREATE TABLE items (id bigserial PRIMARY KEY, embedding vector(3));
```

Or add a vector column to an existing table

```sql
ALTER TABLE items ADD COLUMN embedding vector(3);
```

Also supports [half-precision](#half-precision-vectors), [binary](#binary-vectors), and [sparse](#sparse-vectors) vectors

Insert vectors

```sql
INSERT INTO items (embedding) VALUES ('[1,2,3]'), ('[4,5,6]');
```

Or load vectors in bulk using `COPY` ([example](https://github.com/pgvector/pgvector-python/blob/master/examples/loading/example.py))

```sql
COPY items (embedding) FROM STDIN WITH (FORMAT BINARY);
```

Upsert vectors

```sql
INSERT INTO items (id, embedding) VALUES (1, '[1,2,3]'), (2, '[4,5,6]')
    ON CONFLICT (id) DO UPDATE SET embedding = EXCLUDED.embedding;
```

Update vectors

```sql
UPDATE items SET embedding = '[1,2,3]' WHERE id = 1;
```

Delete vectors

```sql
DELETE FROM items WHERE id = 1;
```

## Querying

Get the nearest neighbors to a vector

```sql
SELECT * FROM items ORDER BY embedding <-> '[3,1,2]' LIMIT 5;
```

Supported distance functions are:

- `<->` - L2 distance
- `<#>` - (negative) inner product
- `<=>` - cosine distance
- `<+>` - L1 distance
- `<~>` - Hamming distance (binary vectors)
- `<%>` - Jaccard distance (binary vectors)

Get the nearest neighbors to a row

```sql
SELECT * FROM items WHERE id != 1 ORDER BY embedding <-> (SELECT embedding FROM items WHERE id = 1) LIMIT 5;
```

Get rows within a certain distance

```sql
SELECT * FROM items WHERE embedding <-> '[3,1,2]' < 5;
```

Note: Combine with `ORDER BY` and `LIMIT` to use an index

#### Distances

Get the distance

```sql
SELECT embedding <-> '[3,1,2]' AS distance FROM items;
```

For inner product, multiply by -1 (since `<#>` returns the negative inner product)

```tsql
SELECT (embedding <#> '[3,1,2]') * -1 AS inner_product FROM items;
```

For cosine similarity, use 1 - cosine distance

```sql
SELECT 1 - (embedding <=> '[3,1,2]') AS cosine_similarity FROM items;
```

#### Aggregates

Average vectors

```sql
SELECT AVG(embedding) FROM items;
```

Average groups of vectors

```sql
SELECT category_id, AVG(embedding) FROM items GROUP BY category_id;
```

## Indexing

By default, pgvector performs exact nearest neighbor search, which provides perfect recall.

You can add an index to use approximate nearest neighbor search, which trades some recall for speed. Unlike typical indexes, you will see different results for queries after adding an approximate index.

Supported index types are:

- [HNSW](#hnsw) — graph index; best in-memory throughput for unfiltered queries and loose filters (`>= 10%` selectivity)
- [IVFFlat](#ivfflat) — inverted-list index; supports [included-column predicate pushdown](#ivfflat-included-columns) (`INCLUDE`) and optional [B-tree pre-filtering](#ivfflat-pre-filtering)
- [ivfincrabitq](#ivfflat-with-rabitq-ivfincrabitq) — `IVFFlat` with `INCLUDE` columns, 1-bit RaBitQ sketches, and bound-driven lazy reranking for selective and memory-constrained workloads

Note: `sql/vector.sql` also includes experimental residual-distance access methods (`ivfincres`, `ivfincres2`, `ivfrqres`); use `ivfincrabitq` or `ivfflat` with `INCLUDE` for real workloads.

## HNSW

An HNSW index creates a multilayer graph. It has better query performance than IVFFlat (in terms of speed-recall tradeoff), but has slower build times and uses more memory. Also, an index can be created without any data in the table since there isn’t a training step like IVFFlat.

Add an index for each distance function you want to use.

L2 distance

```sql
CREATE INDEX ON items USING hnsw (embedding vector_l2_ops);
```

Note: Use `halfvec_l2_ops` for `halfvec` and `sparsevec_l2_ops` for `sparsevec` (and similar with the other distance functions)

Inner product

```sql
CREATE INDEX ON items USING hnsw (embedding vector_ip_ops);
```

Cosine distance

```sql
CREATE INDEX ON items USING hnsw (embedding vector_cosine_ops);
```

L1 distance

```sql
CREATE INDEX ON items USING hnsw (embedding vector_l1_ops);
```

Hamming distance

```sql
CREATE INDEX ON items USING hnsw (embedding bit_hamming_ops);
```

Jaccard distance

```sql
CREATE INDEX ON items USING hnsw (embedding bit_jaccard_ops);
```

Supported types are:

- `vector` - up to 2,000 dimensions
- `halfvec` - up to 4,000 dimensions
- `bit` - up to 64,000 dimensions
- `sparsevec` - up to 1,000 non-zero elements

### Index Options

Specify HNSW parameters

- `m` - the max number of connections per layer (16 by default)
- `ef_construction` - the size of the dynamic candidate list for constructing the graph (64 by default)

```sql
CREATE INDEX ON items USING hnsw (embedding vector_l2_ops) WITH (m = 16, ef_construction = 64);
```

A higher value of `ef_construction` provides better recall at the cost of index build time / insert speed.

### Query Options

Specify the size of the dynamic candidate list for search (40 by default)

```sql
SET hnsw.ef_search = 100;
```

A higher value provides better recall at the cost of speed.

Use `SET LOCAL` inside a transaction to set it for a single query

```sql
BEGIN;
SET LOCAL hnsw.ef_search = 100;
SELECT ...
COMMIT;
```

Specify the max number of tuples to visit (20,000 by default)

```sql
SET hnsw.max_scan_tuples = 20000;
```

Note: This is approximate and does not affect the initial scan

Specify the max amount of memory to use, as a multiple of `work_mem` (1 by default)

```sql
SET hnsw.scan_mem_multiplier = 2;
```

### Index Build Time

Indexes build significantly faster when the graph fits into `maintenance_work_mem`

```sql
SET maintenance_work_mem = '8GB';
```

A notice is shown when the graph no longer fits

```text
NOTICE:  hnsw graph no longer fits into maintenance_work_mem after 100000 tuples
DETAIL:  Building will take significantly more time.
HINT:  Increase maintenance_work_mem to speed up builds.
```

Note: Do not set `maintenance_work_mem` so high that it exhausts the memory on the server

Like other index types, it’s faster to create an index after loading your initial data

You can also speed up index creation by increasing the number of parallel workers (2 by default)

```sql
SET max_parallel_maintenance_workers = 7; -- plus leader
```

For a large number of workers, you may need to increase `max_parallel_workers` (8 by default)

The [index options](#index-options) also have a significant impact on build time (use the defaults unless seeing low recall)

Use [binary quantization](#binary-quantization) for faster build times at scale

### Indexing Progress

Check [indexing progress](https://www.postgresql.org/docs/current/progress-reporting.html#CREATE-INDEX-PROGRESS-REPORTING)

```sql
SELECT phase, round(100.0 * blocks_done / nullif(blocks_total, 0), 1) AS "%" FROM pg_stat_progress_create_index;
```

The phases for HNSW are:

1. `initializing`
2. `loading tuples`

## IVFFlat

An IVFFlat index divides vectors into lists, and then searches a subset of those lists that are closest to the query vector. It has faster build times and uses less memory than HNSW, but has lower query performance (in terms of speed-recall tradeoff).

Three keys to achieving good recall are:

1. Create the index *after* the table has some data
2. Choose an appropriate number of lists - a good place to start is `rows / 1000` for up to 1M rows and `sqrt(rows)` for over 1M rows
3. When querying, specify an appropriate number of [probes](#query-options-1) (higher is better for recall, lower is better for speed) - a good place to start is `sqrt(lists)`

Add an index for each distance function you want to use.

L2 distance

```sql
CREATE INDEX ON items USING ivfflat (embedding vector_l2_ops) WITH (lists = 100);
```

Note: Use `halfvec_l2_ops` for `halfvec` (and similar with the other distance functions)

Inner product

```sql
CREATE INDEX ON items USING ivfflat (embedding vector_ip_ops) WITH (lists = 100);
```

Cosine distance

```sql
CREATE INDEX ON items USING ivfflat (embedding vector_cosine_ops) WITH (lists = 100);
```

Hamming distance

```sql
CREATE INDEX ON items USING ivfflat (embedding bit_hamming_ops) WITH (lists = 100);
```

Supported types are:

- `vector` - up to 2,000 dimensions
- `halfvec` - up to 4,000 dimensions
- `bit` - up to 64,000 dimensions

### Query Options

Specify the number of probes (-1 by default, which means `sqrt(lists)`)

```sql
SET ivfflat.probes = 10;
```

A higher value provides better recall at the cost of speed, and it can be set to the number of lists for exact nearest neighbor search (at which point the planner won’t use the index)

Use `SET LOCAL` inside a transaction to set it for a single query

```sql
BEGIN;
SET LOCAL ivfflat.probes = 10;
SELECT ...
COMMIT;
```

### Index Build Time

Speed up index creation on large tables by increasing the number of parallel workers (2 by default)

```sql
SET max_parallel_maintenance_workers = 7; -- plus leader
```

For a large number of workers, you may also need to increase `max_parallel_workers` (8 by default)

### Indexing Progress

Check [indexing progress](https://www.postgresql.org/docs/current/progress-reporting.html#CREATE-INDEX-PROGRESS-REPORTING)

```sql
SELECT phase, round(100.0 * tuples_done / nullif(tuples_total, 0), 1) AS "%" FROM pg_stat_progress_create_index;
```

The phases for IVFFlat are:

1. `initializing`
2. `performing k-means`
3. `assigning tuples`
4. `loading tuples`

Note: `%` is only populated during the `loading tuples` phase

## IVFFlat with RaBitQ (ivfincrabitq)

`ivfincrabitq` extends `IVFFlat` with a per-list 1-bit RaBitQ sketch chain and optional `INCLUDE` column chains. Instead of reading full-precision vector pages for every passing entry, `ivfincrabitq` scans a small sequential *hot tier* (centroids, rotation matrix, included-column chains, directory, and 1-bit sketches — `4.7%`–`14.0%` of total index size), ranks candidates by a probabilistic distance lower bound, and fetches cold full-precision vector pages lazily only while a lower bound can enter the top-k (`O(k)` exact distances per query).

This keeps throughput near in-memory speed when the full index exceeds `shared_buffers` (46–69 QPS under a 4 GB direct-I/O buffer pool where HNSW and plain `INCLUDE` collapse), beats iterative HNSW on selective and mixed filtered workloads, and speeds up unfiltered `IVFFlat` scans by `2.9x`–`9.7x`.

Add an index with optional `INCLUDE` columns (`lists` is the only storage option).

L2 distance

```sql
CREATE INDEX ON items USING ivfincrabitq (embedding vector_l2_ops)
    INCLUDE (category_id, price) WITH (lists = 100);
```

Inner product

```sql
CREATE INDEX ON items USING ivfincrabitq (embedding vector_ip_ops)
    INCLUDE (category_id, price) WITH (lists = 100);
```

Cosine distance

```sql
CREATE INDEX ON items USING ivfincrabitq (embedding vector_cosine_ops)
    INCLUDE (category_id, price) WITH (lists = 100);
```

Supported scope and limits:

- Key column: `vector` only, up to 2,000 dimensions (does not support `halfvec`, `bit`, `sparsevec`, or L1 distance)
- Included columns: optional (`INCLUDE` may be omitted for unfiltered acceleration); up to 31 columns of fixed-width (`<= 512` B), `varchar(n)`, or `char(n)` (`n <= 512`) such that the cluster header fits on an 8 KiB page (up to 13 four-byte columns alongside `vector(2000)`)
- B-tree pre-filtering (`IvfPrefilterScan`) is not ported to `ivfincrabitq`; use `INCLUDE` instead

### Query Options (ivfincrabitq)

Specify the number of probes (`-1` by default, which means `sqrt(lists)`)

```sql
SET ivfincrabitq.probes = 10;
```

Enable iterative scanning for selective filters (`off` by default)

```sql
SET ivfincrabitq.iterative_scan = relaxed_order;
SET ivfincrabitq.max_probes = 100; -- defaults to 32768
```

Enable or disable included-column predicate pushdown (`on` by default)

```sql
SET ivfincrabitq.include_filter = off;
```

Specify the memory budget for the included-column passing set in kB (`-1` uses `work_mem` by default)

```sql
SET ivfincrabitq.include_mem = 256;
```

Enable or disable RaBitQ sketch pruning (`on` by default; `off` forces exact distance scoring on the same index)

```sql
SET ivfincrabitq.sketch = off;
```

Tune the error-bound width (`1.9` by default; higher values rerank more exact candidates for lower recall loss relative to exact scoring, `<0.56%` loss at `1.9`)

```sql
SET ivfincrabitq.epsilon = 2.5;
```

`ivfincrabitq` reports build progress through `pg_stat_progress_create_index` using the same phases as `IVFFlat`.

## Filtering

There are a few ways to index nearest neighbor queries with a `WHERE` clause.

```sql
SELECT * FROM items WHERE category_id = 123 ORDER BY embedding <-> '[3,1,2]' LIMIT 5;
```

A good place to start is creating an index on the filter column. This can provide fast, exact nearest neighbor search in many cases. Postgres has a number of [index types](https://www.postgresql.org/docs/current/indexes-types.html) for this: B-tree (default), hash, GiST, SP-GiST, GIN, and BRIN.

```sql
CREATE INDEX ON items (category_id);
```

For multiple columns, consider a [multicolumn index](https://www.postgresql.org/docs/current/indexes-multicolumn.html).

```sql
CREATE INDEX ON items (location_id, category_id);
```

Exact indexes work well for conditions that match a low percentage of rows. Otherwise, [approximate indexes](#indexing) can work better.

```sql
CREATE INDEX ON items USING hnsw (embedding vector_l2_ops);
# or
CREATE INDEX ON items USING ivfflat (embedding vector_l2_ops) WITH (lists = 100);
```

With HNSW and plain IVFFlat, filtering is applied *after* the index is scanned. If a condition matches 10% of rows, with HNSW and the default `hnsw.ef_search` of 40, only 4 rows will match on average. For more rows, enable [iterative index scans](#iterative-index-scans), which will automatically scan more of the index when needed.

```sql
SET hnsw.iterative_scan = strict_order;
# or
SET ivfflat.iterative_scan = relaxed_order;
```

For selective and mixed filters, `IVFFlat` (`INCLUDE` or B-tree pre-filtering) and [`ivfincrabitq`](#ivfflat-with-rabitq-ivfincrabitq) push filter evaluation ahead of distance computation (and ahead of full-vector page reads in `ivfincrabitq`):

Workload / Constraint | Recommended Plan
--- | ---
Ultra-selective filter (`<= 0.1%`) on smaller tables | Exact `B-tree + Sort` (chosen automatically by planner cost)
Selective or mixed filters on `vector`, or index larger than RAM | [`ivfincrabitq`](#ivfflat-with-rabitq-ivfincrabitq) with `INCLUDE`
Selective filters needing exact IVFFlat scoring, minimal size (`+2%`–`7%`), or `halfvec`/`bit` | [IVFFlat with `INCLUDE`](#ivfflat-included-columns)
Loose filters (`>= 10%` selectivity) fitting in memory | [HNSW](#hnsw) with `iterative_scan`
Existing unmodified IVFFlat index + existing B-trees (no rebuild) | [IVFFlat B-tree pre-filtering](#ivfflat-pre-filtering)

#### IVFFlat included columns

An IVFFlat index can store scalar columns with `INCLUDE`, decomposed into per-list column chains alongside a compact vector-page directory. For predicates on those columns, `IvfIncludeScan` evaluates arbitrary nested `AND`/`OR` trees on the narrow column chains, skips distance computations for failing entries, and uses the directory to skip reading vector pages with zero matching entries (`10x`–`34x` fewer low-selectivity buffer touches). Queries without filters never open column chains or directories, keeping unfiltered performance within `±1%`–`6%` of plain IVFFlat. The child `IndexScan` retains the full original `Filter` for MVCC visibility and fallback safety.

```sql
CREATE INDEX ON items USING ivfflat (embedding vector_l2_ops)
    INCLUDE (category_id, price) WITH (lists = 100);

SET ivfflat.iterative_scan = relaxed_order;
SET ivfflat.max_probes = 100;

SELECT * FROM items
WHERE ((category_id = 123 OR category_id = 456) AND price < 10)
   OR (category_id = 789 AND note = 'ok')
ORDER BY embedding <-> '[3,1,2]' LIMIT 5;
```

Supported predicates and column rules:

- **Predicates:** arbitrarily nested `AND` and `OR` trees over included columns using `=`, `<`, `<=`, `>`, `>=`, `BETWEEN`, `IN` / `= ANY`, and `IS NULL` (`IS NOT NULL` and `NOT` are not pushed), with full support for explicit collations. On mixed `AND` clauses (such as `category_id = 789 AND note = 'ok'`), pushable branches still run inside the scan while unpushable branches stay on the child `Filter`; an `OR` group pushes only when all branches are pushable.
- **Columns:** single vector key column (`vector`, `halfvec`, or `bit`) and up to 31 `INCLUDE` columns. Included columns must be fixed-length (`<= 512` B), `varchar(n)`, or `char(n)` with `n <= 512` (`text`, `bytea`, `numeric`, and arrays are not supported; `NULL` included values are supported). Each cluster header holding all chain pointers and its centroid must fit on an 8 KiB page (up to 14 four-byte columns alongside `vector(2000)`).
- **Maintenance and safety:** supports incremental `INSERT`, `UPDATE`, and `DELETE`/`VACUUM` without rebuilding; under Row-Level Security, only leakproof or policy predicates are pushed.

A selective filter still needs enough probes or `iterative_scan = relaxed_order` for recall (`ivfflat.probes = 1` is too low). If a B-tree already exists on the filter column, disable B-tree pre-filtering (`SET ivfflat.prefilter = off`) when queries are covered by `INCLUDE` so `IvfPrefilterScan` does not compete with `IvfIncludeScan` at medium selectivity.

Enable or disable included-column filtering (`on` by default)

```sql
SET ivfflat.include_filter = off;
```

Specify the memory budget for the included-column passing set in kB (`-1` uses `work_mem` by default)

```sql
SET ivfflat.include_mem = 256;
```

#### IVFFlat Pre-filtering

For unmodified `IVFFlat` indexes when a B-tree (or expression / partial B-tree) index already exists on the filter column, pgvector can evaluate top-level conjunctive predicates *before* distance computations without rebuilding the vector index. The planner builds an `IvfPrefilterScan` that drains matching heap TIDs from the B-tree into an in-memory hash set, and the IVFFlat scan skips non-matching candidates while keeping the original `Filter` for correctness.

```sql
CREATE INDEX ON items (category_id);
CREATE INDEX ON items USING ivfflat (embedding vector_l2_ops) WITH (lists = 100);

SET ivfflat.iterative_scan = relaxed_order;
SET ivfflat.max_probes = 100;

EXPLAIN SELECT * FROM items WHERE category_id = 123 ORDER BY embedding <-> '[3,1,2]' LIMIT 5;
```

Supported filter forms: `=`, `<`, `<=`, `>`, `>=`, `BETWEEN`, `IN` / `= ANY`, and `IS NULL`, including expression and partial B-tree indexes. The B-tree must already exist — pgvector does not create it.

Limitations compared to `INCLUDE` and `ivfincrabitq`:

- Supports only top-level `AND` clauses (excludes `OR` and `NOT` trees) and requires constraining a leading column of a B-tree index
- Drains a table-wide TID hash set proportional to selectivity (`O(sigma * N)`), cannot skip vector pages inside a probed list, and can regress at high selectivity (`>= 10%`) on large tables
- Not supported on `ivfincrabitq`

Enable or disable pre-filtering (`on` by default)

```sql
SET ivfflat.prefilter = off;
```

Specify the memory budget for the prefilter TID set in kB (`-1` uses `work_mem` by default)

```sql
SET ivfflat.prefilter_mem = 256;
```

If filtering by only a few distinct values, consider [partial indexing](https://www.postgresql.org/docs/current/indexes-partial.html).

```sql
CREATE INDEX ON items USING hnsw (embedding vector_l2_ops) WHERE (category_id = 123);
```

If filtering by many different values, consider [partitioning](https://www.postgresql.org/docs/current/ddl-partitioning.html).

```sql
CREATE TABLE items (embedding vector(3), category_id int) PARTITION BY LIST (category_id);
```

If filtering by distance, use a [materialized CTE](https://www.postgresql.org/docs/current/queries-with.html#QUERIES-WITH-CTE-MATERIALIZATION) and place the distance filter outside of it for best performance with HNSW (due to the [current behavior](https://www.postgresql.org/message-id/flat/CAOdR5yGUoMQ6j7M5hNUXrySzaqZVGf_Ne%2B8fwZMRKTFxU1nbJg%40mail.gmail.com) of the Postgres executor).

```sql
WITH nearest_items AS MATERIALIZED (
    SELECT id, embedding <-> '[1,2,3]' AS distance FROM items ORDER BY distance LIMIT 5
) SELECT * FROM nearest_items WHERE distance < 5 ORDER BY distance;
```

## Multitenancy

For applications with multiple tenants, sharing an approximate index between tenants means vectors from one tenant can affect recall (and speed) for other tenants.

For tenant isolation, use [list partitioning](https://www.postgresql.org/docs/current/ddl-partitioning.html) or separate tables.

```sql
CREATE TABLE items (customer_id int, embedding vector(3)) PARTITION BY LIST (customer_id);
```

## Half-Precision Vectors

Use the `halfvec` type to store half-precision vectors

```sql
CREATE TABLE items (id bigserial PRIMARY KEY, embedding halfvec(3));
```

## Half-Precision Indexing

Index vectors at half precision for smaller indexes

```sql
CREATE INDEX ON items USING hnsw ((embedding::halfvec(3)) halfvec_l2_ops);
```

Get the nearest neighbors

```sql
SELECT * FROM items ORDER BY embedding::halfvec(3) <-> '[1,2,3]' LIMIT 5;
```

## Binary Vectors

Use the `bit` type to store binary vectors ([example](https://github.com/pgvector/pgvector-python/blob/master/examples/imagehash/example.py))

```sql
CREATE TABLE items (id bigserial PRIMARY KEY, embedding bit(3));
INSERT INTO items (embedding) VALUES ('000'), ('111');
```

Get the nearest neighbors by Hamming distance

```sql
SELECT * FROM items ORDER BY embedding <~> '101' LIMIT 5;
```

Also supports Jaccard distance (`<%>`)

## Binary Quantization

Use expression indexing for binary quantization

```sql
CREATE INDEX ON items USING hnsw ((binary_quantize(embedding)::bit(3)) bit_hamming_ops);
```

Get the nearest neighbors by Hamming distance

```sql
SELECT * FROM items ORDER BY binary_quantize(embedding)::bit(3) <~> binary_quantize('[1,-2,3]') LIMIT 5;
```

Re-rank by the original vectors for better recall

```sql
SELECT * FROM (
    SELECT * FROM items ORDER BY binary_quantize(embedding)::bit(3) <~> binary_quantize('[1,-2,3]') LIMIT 20
) ORDER BY embedding <=> '[1,-2,3]' LIMIT 5;
```

## Sparse Vectors

Use the `sparsevec` type to store sparse vectors

```sql
CREATE TABLE items (id bigserial PRIMARY KEY, embedding sparsevec(5));
```

Insert vectors

```sql
INSERT INTO items (embedding) VALUES ('{1:1,3:2,5:3}/5'), ('{1:4,3:5,5:6}/5');
```

The format is `{index1:value1,index2:value2}/dimensions` and indices start at 1 like SQL arrays

Get the nearest neighbors by L2 distance

```sql
SELECT * FROM items ORDER BY embedding <-> '{1:3,3:1,5:2}/5' LIMIT 5;
```

## Hybrid Search

Use together with Postgres [full-text search](https://www.postgresql.org/docs/current/textsearch-intro.html) for hybrid search.

```sql
SELECT id, content FROM items, plainto_tsquery('hello search') query
    WHERE textsearch @@ query ORDER BY ts_rank_cd(textsearch, query) DESC LIMIT 5;
```

You can use [Reciprocal Rank Fusion](https://github.com/pgvector/pgvector-python/blob/master/examples/hybrid_search/rrf.py) or a [cross-encoder](https://github.com/pgvector/pgvector-python/blob/master/examples/hybrid_search/cross_encoder.py) to combine results.

## Indexing Subvectors

Use expression indexing to index subvectors

```sql
CREATE INDEX ON items USING hnsw ((subvector(embedding, 1, 3)::vector(3)) vector_cosine_ops);
```

Get the nearest neighbors by cosine distance

```sql
SELECT * FROM items ORDER BY subvector(embedding, 1, 3)::vector(3) <=> subvector('[1,2,3,4,5]'::vector, 1, 3) LIMIT 5;
```

Re-rank by the full vectors for better recall

```sql
SELECT * FROM (
    SELECT * FROM items ORDER BY subvector(embedding, 1, 3)::vector(3) <=> subvector('[1,2,3,4,5]'::vector, 1, 3) LIMIT 20
) ORDER BY embedding <=> '[1,2,3,4,5]' LIMIT 5;
```

## Performance

### Tuning

Use a tool like [PgTune](https://pgtune.leopard.in.ua/) to set initial values for Postgres server parameters. For instance, `shared_buffers` should typically be 25% of the server’s memory. You can find the config file with:

```sql
SHOW config_file;
```

And check individual settings with:

```sql
SHOW shared_buffers;
```

Be sure to restart Postgres for changes to take effect.

### Storing

Use the `halfvec` type instead of `vector` for a smaller working set.

Use `PLAIN` storage for best performance.

```sql
CREATE TABLE items (embedding halfvec(3) STORAGE PLAIN);
```

### Loading

Use `COPY` for bulk loading data ([example](https://github.com/pgvector/pgvector-python/blob/master/examples/loading/example.py)).

```sql
COPY items (embedding) FROM STDIN WITH (FORMAT BINARY);
```

Add any indexes *after* loading the initial data for best performance.

### Indexing

See index build time for [HNSW](#index-build-time) and [IVFFlat](#index-build-time-1).

Use [binary quantization](#binary-quantization) for smaller indexes and faster build times at scale.

In production environments, create indexes concurrently to avoid blocking writes.

```sql
CREATE INDEX CONCURRENTLY ...
```

### Querying

Use `EXPLAIN (ANALYZE, BUFFERS)` to debug performance.

```sql
EXPLAIN (ANALYZE, BUFFERS) SELECT * FROM items ORDER BY embedding <-> '[3,1,2]' LIMIT 5;
```

For filtered IVFFlat and `ivfincrabitq` scans, `EXPLAIN (ANALYZE)` also reports pushdown diagnostics:

- `Include Filter` / `Include Fallback: memory` — the compiled `AND`/`OR` filter pushed into `IvfIncludeScan` or `IvfincrabitqIncludeScan` (or fallback reason if `include_mem` was exceeded)
- `Sketch Candidates` / `Exact Distances` / `Sketch Fallback: memory` — RaBitQ candidates scored vs. lazy exact distances evaluated in `ivfincrabitq`
- `Prefilter` / `Prefilter TIDs` / `Prefilter Fallback` — B-tree prefilter clauses, drained TID count, and any runtime fallback (`memory`, `disabled`, or `index`)

#### Exact Search

To speed up queries without an index, increase `max_parallel_workers_per_gather`.

```sql
SET max_parallel_workers_per_gather = 4;
```

If vectors are normalized to length 1 (like [OpenAI embeddings](https://platform.openai.com/docs/guides/embeddings#which-distance-function-should-i-use)), use inner product for best performance.

```tsql
SELECT * FROM items ORDER BY embedding <#> '[3,1,2]' LIMIT 5;
```

#### Approximate Search

Use [binary quantization](#binary-quantization) with re-ranking to keep indexes in-memory at scale.

To speed up queries with an IVFFlat index, increase the number of inverted lists (at the expense of recall).

```sql
CREATE INDEX ON items USING ivfflat (embedding vector_l2_ops) WITH (lists = 1000);
```

### Vacuuming

Vacuuming can take a while for HNSW indexes. Speed it up by reindexing first.

```sql
REINDEX INDEX CONCURRENTLY index_name;
VACUUM table_name;
```

View vacuuming progress (starting with 1.0)

```sql
SET client_min_messages = DEBUG;
VACUUM table_name;
```

## Scaling

For a smaller working set:

1. Use the `halfvec` type instead of `vector` for tables
2. Use [binary quantization](#binary-quantization) for indexes (with re-ranking for search)
3. Use [`ivfincrabitq`](#ivfflat-with-rabitq-ivfincrabitq) for `vector` workloads whose full index exceeds `shared_buffers` — only the `4.7%`–`14.0%` hot tier is scanned sequentially per list while full vectors are read lazily (`O(k)` pages per query)

Scale vertically by increasing memory, CPU, and storage on a single instance. Use existing tools to [tune parameters](#tuning) and [monitor performance](#monitoring).

Scale horizontally with [replicas](https://www.postgresql.org/docs/current/hot-standby.html), or use [Citus](https://github.com/citusdata/citus), [PgDog](https://github.com/pgdogdev/pgdog), or another approach for sharding ([example](https://github.com/pgvector/pgvector-python/blob/master/examples/citus/example.py)).

## Monitoring

Use existing tools like [pg_stat_statements](https://www.postgresql.org/docs/current/pgstatstatements.html) or [PgHero](https://github.com/ankane/pghero) to monitor performance.

Monitor recall by comparing results from approximate search with exact search.

```sql
BEGIN;
SET LOCAL enable_indexscan = off; -- use exact search
SELECT ...
COMMIT;
```

## Languages

Use pgvector from any language with a Postgres client. You can even generate and store vectors in one language and query them in another.

Language | Libraries / Examples
--- | ---
Ada | [pgvector-ada](https://github.com/pgvector/pgvector-ada)
Algol | [pgvector-algol](https://github.com/pgvector/pgvector-algol)
C | [pgvector-c](https://github.com/pgvector/pgvector-c)
C++ | [pgvector-cpp](https://github.com/pgvector/pgvector-cpp)
C#, F#, Visual Basic | [pgvector-dotnet](https://github.com/pgvector/pgvector-dotnet)
COBOL | [pgvector-cobol](https://github.com/pgvector/pgvector-cobol)
Crystal | [pgvector-crystal](https://github.com/pgvector/pgvector-crystal)
D | [pgvector-d](https://github.com/pgvector/pgvector-d)
Dart | [pgvector-dart](https://github.com/pgvector/pgvector-dart)
Elixir | [pgvector-elixir](https://github.com/pgvector/pgvector-elixir)
Erlang | [pgvector-erlang](https://github.com/pgvector/pgvector-erlang)
Fortran | [pgvector-fortran](https://github.com/pgvector/pgvector-fortran)
Gleam | [pgvector-gleam](https://github.com/pgvector/pgvector-gleam)
Go | [pgvector-go](https://github.com/pgvector/pgvector-go)
Haskell | [pgvector-haskell](https://github.com/pgvector/pgvector-haskell)
Java, Kotlin, Groovy, Scala | [pgvector-java](https://github.com/pgvector/pgvector-java)
JavaScript, TypeScript | [pgvector-node](https://github.com/pgvector/pgvector-node)
Julia | [Pgvector.jl](https://github.com/pgvector/Pgvector.jl)
Lisp | [pgvector-lisp](https://github.com/pgvector/pgvector-lisp)
Lua | [pgvector-lua](https://github.com/pgvector/pgvector-lua)
Nim | [pgvector-nim](https://github.com/pgvector/pgvector-nim)
OCaml | [pgvector-ocaml](https://github.com/pgvector/pgvector-ocaml)
Pascal | [pgvector-pascal](https://github.com/pgvector/pgvector-pascal)
Perl | [pgvector-perl](https://github.com/pgvector/pgvector-perl)
PHP | [pgvector-php](https://github.com/pgvector/pgvector-php)
Prolog | [pgvector-prolog](https://github.com/pgvector/pgvector-prolog)
Python | [pgvector-python](https://github.com/pgvector/pgvector-python)
R | [pgvector-r](https://github.com/pgvector/pgvector-r)
Racket | [pgvector-racket](https://github.com/pgvector/pgvector-racket)
Raku | [pgvector-raku](https://github.com/pgvector/pgvector-raku)
Ruby | [pgvector-ruby](https://github.com/pgvector/pgvector-ruby), [Neighbor](https://github.com/ankane/neighbor)
Rust | [pgvector-rust](https://github.com/pgvector/pgvector-rust)
Swift | [pgvector-swift](https://github.com/pgvector/pgvector-swift)
Tcl | [pgvector-tcl](https://github.com/pgvector/pgvector-tcl)
Zig | [pgvector-zig](https://github.com/pgvector/pgvector-zig)

## Frequently Asked Questions

#### How many vectors can be stored in a single table?

A non-partitioned table has a limit of 32 TB by default in Postgres. A partitioned table can have thousands of partitions of that size.

#### Is replication supported?

Yes, pgvector uses the write-ahead log (WAL), which allows for replication and point-in-time recovery.

#### What if I want to index vectors with more than 2,000 dimensions?

You can use [half-precision vectors](#half-precision-vectors) or [half-precision indexing](#half-precision-indexing) to index up to 4,000 dimensions or [binary quantization](#binary-quantization) to index up to 64,000 dimensions. Other options are [indexing subvectors](#indexing-subvectors) (for models that support it) or [dimensionality reduction](https://en.wikipedia.org/wiki/Dimensionality_reduction).

#### Can I store vectors with different dimensions in the same column?

You can use `vector` as the type (instead of `vector(n)`).

```sql
CREATE TABLE embeddings (model_id bigint, item_id bigint, embedding vector, PRIMARY KEY (model_id, item_id));
```

However, you can only create indexes on rows with the same number of dimensions (using [expression](https://www.postgresql.org/docs/current/indexes-expressional.html) and [partial](https://www.postgresql.org/docs/current/indexes-partial.html) indexing):

```sql
CREATE INDEX ON embeddings USING hnsw ((embedding::vector(3)) vector_l2_ops) WHERE (model_id = 123);
```

and query with:

```sql
SELECT * FROM embeddings WHERE model_id = 123 ORDER BY embedding::vector(3) <-> '[3,1,2]' LIMIT 5;
```

#### Can I store vectors with more precision?

You can use the `double precision[]` or `numeric[]` type to store vectors with more precision.

```sql
CREATE TABLE items (id bigserial PRIMARY KEY, embedding double precision[]);

-- use {} instead of [] for Postgres arrays
INSERT INTO items (embedding) VALUES ('{1,2,3}'), ('{4,5,6}');
```

Optionally, add a [check constraint](https://www.postgresql.org/docs/current/ddl-constraints.html) to ensure data can be converted to the `vector` type and has the expected dimensions.

```sql
ALTER TABLE items ADD CHECK (vector_dims(embedding::vector) = 3);
```

Use [expression indexing](https://www.postgresql.org/docs/current/indexes-expressional.html) to index (at a lower precision):

```sql
CREATE INDEX ON items USING hnsw ((embedding::vector(3)) vector_l2_ops);
```

and query with:

```sql
SELECT * FROM items ORDER BY embedding::vector(3) <-> '[3,1,2]' LIMIT 5;
```

#### Do indexes need to fit into memory?

No, but like other index types, you’ll likely see better performance if they do. You can get the size of an index with:

```sql
SELECT pg_size_pretty(pg_relation_size('index_name'));
```

Use [half-precision indexing](#half-precision-indexing) or [binary quantization](#binary-quantization) for smaller indexes.

## Troubleshooting

#### Why isn’t a query using an index?

The query needs to have an `ORDER BY` and `LIMIT`, and the `ORDER BY` must be the result of a distance operator (not an expression) in ascending order.

```sql
-- index
ORDER BY embedding <=> '[3,1,2]' LIMIT 5;

-- no index
ORDER BY 1 - (embedding <=> '[3,1,2]') DESC LIMIT 5;
```

You can encourage the planner to use an index for a query with:

```sql
BEGIN;
SET LOCAL enable_seqscan = off;
SELECT ...
COMMIT;
```

Also, if the table is small, a table scan may be faster.

#### Why isn’t a query using a parallel table scan?

The planner doesn’t consider [out-of-line storage](https://www.postgresql.org/docs/current/storage-toast.html) in cost estimates, which can make a serial scan look cheaper. You can reduce the cost of a parallel scan for a query with:

```sql
BEGIN;
SET LOCAL min_parallel_table_scan_size = 1;
SET LOCAL parallel_setup_cost = 1;
SELECT ...
COMMIT;
```

or choose to store vectors inline:

```sql
ALTER TABLE items ALTER COLUMN embedding SET STORAGE PLAIN;
```

#### Why are there less results for a query after adding an HNSW index?

Results are limited by the max number of tuples to visit (`hnsw.max_scan_tuples`) and max amount of memory to use (`work_mem` * `hnsw.scan_mem_multiplier`).

Before 1.0, enable [iterative index scans](https://github.com/pgvector/pgvector/tree/v0.8.7#iterative-index-scans).

```sql
SET hnsw.iterative_scan = strict_order;
```

Also, note that `NULL` vectors are not indexed (as well as zero vectors for cosine distance).

#### Why are there less results for a query after adding an IVFFlat index?

The index was likely created with too little data for the number of lists. Drop the index until the table has more data.

```sql
DROP INDEX index_name;
```

Results can also be limited by the number of probes (`ivfflat.probes`, or `ivfincrabitq.probes`). Enabling iterative index scans can address this, especially with selective `WHERE` filters.

```sql
SET ivfflat.iterative_scan = relaxed_order;
SET ivfflat.max_probes = 100;
-- or for ivfincrabitq:
SET ivfincrabitq.iterative_scan = relaxed_order;
SET ivfincrabitq.max_probes = 100;
```

Note: This allows results to be slightly out of order by distance (use a materialized CTE to get strict ordering)

Also, note that `NULL` vectors are not indexed (as well as zero vectors for cosine distance).

## Reference

- [Vector](#vector-type)
- [Halfvec](#halfvec-type)
- [Bit](#bit-type)
- [Sparsevec](#sparsevec-type)

### Vector Type

Each vector takes `4 * dimensions + 8` bytes of storage. Each element is a single-precision floating-point number (like the `real` type in Postgres), and all elements must be finite (no `NaN`, `Infinity` or `-Infinity`). Vectors can have up to 16,000 dimensions.

### Vector Operators

Operator | Description | Added
--- | --- | ---
\+ | element-wise addition |
\- | element-wise subtraction |
\* | element-wise multiplication | 0.5.0
\|\| | concatenate | 0.7.0
<-> | Euclidean distance |
<#> | negative inner product |
<=> | cosine distance |
<+> | taxicab distance | 0.7.0

### Vector Functions

Function | Description | Added
--- | --- | ---
binary_quantize(vector) → bit | binary quantize | 0.7.0
cosine_distance(vector, vector) → double precision | cosine distance |
inner_product(vector, vector) → double precision | inner product |
l1_distance(vector, vector) → double precision | taxicab distance | 0.5.0
l2_distance(vector, vector) → double precision | Euclidean distance |
l2_normalize(vector) → vector | normalize with Euclidean norm | 0.7.0
subvector(vector, integer, integer) → vector | subvector | 0.7.0
vector_dims(vector) → integer | number of dimensions |
vector_norm(vector) → double precision | Euclidean norm |

### Vector Aggregate Functions

Function | Description | Added
--- | --- | ---
avg(vector) → vector | average |
sum(vector) → vector | sum | 0.5.0

### Halfvec Type

Each half vector takes `2 * dimensions + 8` bytes of storage. Each element is a half-precision floating-point number, and all elements must be finite (no `NaN`, `Infinity` or `-Infinity`). Half vectors can have up to 16,000 dimensions.

### Halfvec Operators

Operator | Description | Added
--- | --- | ---
\+ | element-wise addition | 0.7.0
\- | element-wise subtraction | 0.7.0
\* | element-wise multiplication | 0.7.0
\|\| | concatenate | 0.7.0
<-> | Euclidean distance | 0.7.0
<#> | negative inner product | 0.7.0
<=> | cosine distance | 0.7.0
<+> | taxicab distance | 0.7.0

### Halfvec Functions

Function | Description | Added
--- | --- | ---
binary_quantize(halfvec) → bit | binary quantize | 0.7.0
cosine_distance(halfvec, halfvec) → double precision | cosine distance | 0.7.0
inner_product(halfvec, halfvec) → double precision | inner product | 0.7.0
l1_distance(halfvec, halfvec) → double precision | taxicab distance | 0.7.0
l2_distance(halfvec, halfvec) → double precision | Euclidean distance | 0.7.0
l2_norm(halfvec) → double precision | Euclidean norm | 0.7.0
l2_normalize(halfvec) → halfvec | normalize with Euclidean norm | 0.7.0
subvector(halfvec, integer, integer) → halfvec | subvector | 0.7.0
vector_dims(halfvec) → integer | number of dimensions | 0.7.0

### Halfvec Aggregate Functions

Function | Description | Added
--- | --- | ---
avg(halfvec) → halfvec | average | 0.7.0
sum(halfvec) → halfvec | sum | 0.7.0

### Bit Type

Each bit vector takes `dimensions / 8 + 8` bytes of storage. See the [Postgres docs](https://www.postgresql.org/docs/current/datatype-bit.html) for more info.

### Bit Operators

Operator | Description | Added
--- | --- | ---
<~> | Hamming distance | 0.7.0
<%> | Jaccard distance | 0.7.0

### Bit Functions

Function | Description | Added
--- | --- | ---
hamming_distance(bit, bit) → double precision | Hamming distance | 0.7.0
jaccard_distance(bit, bit) → double precision | Jaccard distance | 0.7.0

### Sparsevec Type

Each sparse vector takes `8 * non-zero elements + 16` bytes of storage. Each element is a single-precision floating-point number, and all elements must be finite (no `NaN`, `Infinity` or `-Infinity`). Sparse vectors can have up to 16,000 non-zero elements.

### Sparsevec Operators

Operator | Description | Added
--- | --- | ---
<-> | Euclidean distance | 0.7.0
<#> | negative inner product | 0.7.0
<=> | cosine distance | 0.7.0
<+> | taxicab distance | 0.7.0

### Sparsevec Functions

Function | Description | Added
--- | --- | ---
cosine_distance(sparsevec, sparsevec) → double precision | cosine distance | 0.7.0
inner_product(sparsevec, sparsevec) → double precision | inner product | 0.7.0
l1_distance(sparsevec, sparsevec) → double precision | taxicab distance | 0.7.0
l2_distance(sparsevec, sparsevec) → double precision | Euclidean distance | 0.7.0
l2_norm(sparsevec) → double precision | Euclidean norm | 0.7.0
l2_normalize(sparsevec) → sparsevec | normalize with Euclidean norm | 0.7.0
vector_dims(sparsevec) → integer | number of dimensions | 1.0.0

## Installation Notes - Linux and Mac

### Postgres Location

If your machine has multiple Postgres installations, specify the path to [pg_config](https://www.postgresql.org/docs/current/app-pgconfig.html) with:

```sh
export PG_CONFIG=/Library/PostgreSQL/19/bin/pg_config
```

Then re-run the installation instructions (run `make clean` before `make` if needed). If `sudo` is needed for `make install`, use:

```sh
sudo --preserve-env=PG_CONFIG make install
```

A few common paths on Mac are:

- EDB installer - `/Library/PostgreSQL/19/bin/pg_config`
- Homebrew (arm64) - `/opt/homebrew/opt/postgresql@19/bin/pg_config`
- Homebrew (x86-64) - `/usr/local/opt/postgresql@19/bin/pg_config`

Note: Replace `19` with your Postgres server version

### Missing Header

If compilation fails with `fatal error: postgres.h: No such file or directory`, make sure Postgres development files are installed on the server.

For Ubuntu and Debian, use:

```sh
sudo apt install postgresql-server-dev-19
```

Note: Replace `19` with your Postgres server version

### Missing SDK

If compilation fails and the output includes `warning: no such sysroot directory` on Mac, your Postgres installation points to a path that no longer exists.

```sh
pg_config --cppflags
```

Reinstall Postgres to fix this.

## Installation Notes - Windows

### Missing Header

If compilation fails with `Cannot open include file: 'postgres.h': No such file or directory`, make sure `PGROOT` is correct.

### Mismatched Architecture

If compilation fails with `error C2196: case value '4' already used`, make sure you’re using the `x64 Native Tools Command Prompt`. Then run `nmake /F Makefile.win clean` and re-run the installation instructions.

### Missing Symbol

If linking fails with `unresolved external symbol float_to_shortest_decimal_bufn` with Postgres 17.0-17.2, upgrade to Postgres 17.3+.

### Permissions

If installation fails with `Access is denied`, re-run the installation instructions as an administrator.

## Additional Installation Methods

### Docker

Get the [Docker image](https://hub.docker.com/r/pgvector/pgvector) with:

```sh
docker pull pgvector/pgvector:pg19-trixie
```

This adds pgvector to the [Postgres image](https://hub.docker.com/_/postgres) (replace `19` with your Postgres server version, and run it the same way).

Supported tags are:

- `pg19-trixie`, `1.0.0-pg19-trixie`, `pg19`, `1.0.0-pg19`
- `pg18-trixie`, `1.0.0-pg18-trixie`, `pg18`, `1.0.0-pg18`
- `pg17-trixie`, `1.0.0-pg17-trixie`, `pg17`, `1.0.0-pg17`
- `pg16-trixie`, `1.0.0-pg16-trixie`, `pg16`, `1.0.0-pg16`
- `pg15-trixie`, `1.0.0-pg15-trixie`, `pg15`, `1.0.0-pg15`
- `pg19-bookworm`, `1.0.0-pg19-bookworm`
- `pg18-bookworm`, `1.0.0-pg18-bookworm`
- `pg17-bookworm`, `1.0.0-pg17-bookworm`
- `pg16-bookworm`, `1.0.0-pg16-bookworm`
- `pg15-bookworm`, `1.0.0-pg15-bookworm`

You can also build the image manually:

```sh
git clone --branch v1.0.0 https://github.com/pgvector/pgvector.git
cd pgvector
docker build --pull --build-arg PG_MAJOR=19 -t myuser/pgvector .
```

If you increase `maintenance_work_mem`, make sure `--shm-size` is at least that size to avoid an error with parallel HNSW index builds.

```sh
docker run --shm-size=1g ...
```

### Homebrew

With Homebrew Postgres, you can use:

```sh
brew install pgvector
```

Note: This only adds it to the `postgresql@19` and `postgresql@18` formulas

### PGXN

Install from the [PostgreSQL Extension Network](https://pgxn.org/dist/vector) with:

```sh
pgxn install vector
```

### APT

Debian and Ubuntu packages are available from the [PostgreSQL APT Repository](https://wiki.postgresql.org/wiki/Apt). Follow the [setup instructions](https://wiki.postgresql.org/wiki/Apt#Quickstart) and run:

```sh
sudo apt install postgresql-19-pgvector
```

Note: Replace `19` with your Postgres server version

### Yum

RPM packages are available from the [PostgreSQL Yum Repository](https://yum.postgresql.org/). Follow the [setup instructions](https://www.postgresql.org/download/linux/redhat/) for your distribution and run:

```sh
sudo yum install pgvector_19
# or
sudo dnf install pgvector_19
```

Note: Replace `19` with your Postgres server version

### pkg

Install the FreeBSD package with:

```sh
pkg install postgresql18-pgvector
```

or the port with:

```sh
cd /usr/ports/databases/pgvector
make install
```

### pacman

Install the Arch Linux package with:

```sh
pacman -S pgvector
```

### APK

Install the Alpine package with:

```sh
apk add postgresql-pgvector
```

### conda-forge

With Conda Postgres, install from [conda-forge](https://anaconda.org/conda-forge/pgvector) with:

```sh
conda install -c conda-forge pgvector
```

This method is [community-maintained](https://github.com/conda-forge/pgvector-feedstock) by [@mmcauliffe](https://github.com/mmcauliffe)

### Postgres.app

Download the [latest release](https://postgresapp.com/downloads.html).

## Hosted Postgres

pgvector is available on [these providers](https://github.com/pgvector/pgvector/issues/54).

## Upgrading

[Install](#installation) the latest version (use the same method as the original installation). Then in each database you want to upgrade, run:

```sql
ALTER EXTENSION vector UPDATE;
```

You can check the version in the current database with:

```sql
SELECT extversion FROM pg_extension WHERE extname = 'vector';
```

## Upgrade Notes

### 1.0

#### HNSW

pgvector 1.0 enables iterative index scans by default for HNSW. Unfortunately, this can cause a performance regression for queries with a distance filter due to the [current behavior](https://www.postgresql.org/message-id/flat/CAOdR5yGUoMQ6j7M5hNUXrySzaqZVGf_Ne%2B8fwZMRKTFxU1nbJg%40mail.gmail.com) of the Postgres executor.

```sql
SELECT id FROM items WHERE embedding <-> '[1,2,3]' < 5 ORDER BY embedding <-> '[1,2,3]' LIMIT 5;
```

Before upgrading, update these queries to use a materialized CTE and place the distance filter outside of it

```sql
WITH nearest_items AS MATERIALIZED (
    SELECT id, embedding <-> '[1,2,3]' AS distance FROM items ORDER BY distance LIMIT 5
) SELECT id FROM nearest_items WHERE distance < 5 ORDER BY distance;
```

Or you can disable iterative index scans by default

```sql
ALTER DATABASE dbname SET hnsw.iterative_scan = off;
```

#### IVFFlat

The default number of probes is now `sqrt(lists)` to provide better recall when not set. You can restore the previous value if needed with:

```sql
ALTER DATABASE dbname SET ivfflat.probes = 1;
```

#### I/O

Indexes now support asynchronous I/O. For best performance, make sure `effective_io_concurrency` is [set correctly](#tuning) for your hardware.

```sql
SHOW effective_io_concurrency;
```

#### Docker

Docker tags now use Trixie by default to match the [Postgres image](https://hub.docker.com/_/postgres). Tags for Bookworm are [still supported](#docker).

## Thanks

Thanks to:

- [PASE: PostgreSQL Ultra-High-Dimensional Approximate Nearest Neighbor Search Extension](https://dl.acm.org/doi/pdf/10.1145/3318464.3386131)
- [Faiss: A Library for Efficient Similarity Search and Clustering of Dense Vectors](https://github.com/facebookresearch/faiss)
- [Using the Triangle Inequality to Accelerate k-means](https://cdn.aaai.org/ICML/2003/ICML03-022.pdf)
- [k-means++: The Advantage of Careful Seeding](https://theory.stanford.edu/~sergei/papers/kMeansPP-soda.pdf)
- [Concept Decompositions for Large Sparse Text Data using Clustering](https://www.cs.utexas.edu/users/inderjit/public_papers/concept_mlj.pdf)
- [Efficient and Robust Approximate Nearest Neighbor Search using Hierarchical Navigable Small World Graphs](https://arxiv.org/pdf/1603.09320)

## History

View the [changelog](https://github.com/pgvector/pgvector/blob/master/CHANGELOG.md)

## Contributing

Everyone is encouraged to help improve this project. Here are a few ways you can help:

- [Report bugs](https://github.com/pgvector/pgvector/issues)
- Fix bugs and [submit pull requests](https://github.com/pgvector/pgvector/pulls)
- Write, clarify, or fix documentation
- Suggest or add new features

To get started with development:

```sh
git clone https://github.com/pgvector/pgvector.git
cd pgvector
make
make install
```

To run all tests:

```sh
make installcheck        # regression tests
make prove_installcheck  # TAP tests
```

To run single tests:

```sh
make installcheck REGRESS=functions                            # regression test
make prove_installcheck PROVE_TESTS=test/t/001_ivfflat_wal.pl  # TAP test
```

To enable assertions:

```sh
make clean && PG_CFLAGS="-DUSE_ASSERT_CHECKING" make && make install
```

To enable benchmarking:

```sh
make clean && PG_CFLAGS="-DHNSW_BENCH -DIVFFLAT_BENCH" make && make install
```

To show memory usage:

```sh
make clean && PG_CFLAGS="-DHNSW_MEMORY -DIVFFLAT_MEMORY" make && make install
```

To get k-means metrics:

```sh
make clean && PG_CFLAGS="-DIVFFLAT_KMEANS_DEBUG" make && make install
```

Resources for contributors

- [Extension Building Infrastructure](https://www.postgresql.org/docs/current/extend-pgxs.html)
- [Index Access Method Interface Definition](https://www.postgresql.org/docs/current/indexam.html)
- [Generic WAL Records](https://www.postgresql.org/docs/current/generic-wal.html)
