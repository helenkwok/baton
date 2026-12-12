-- History store for the gateway's point states (written by streams/history.yaml, read by streams/map.yaml).
-- One row per state change, time stamped by the gateway; republished identical states are deduplicated.
-- SPDX-License-Identifier: Apache-2.0
CREATE TABLE IF NOT EXISTS bms_state (
  site SYMBOL,
  path SYMBOL,
  value DOUBLE,
  quality SYMBOL,
  cmd_value DOUBLE,
  cmd_priority LONG,
  ts TIMESTAMP
) TIMESTAMP(ts) PARTITION BY DAY WAL
DEDUP UPSERT KEYS(ts, site, path);
