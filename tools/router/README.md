# Gateway question router

A tiny model that picks which gateway tool answers an operator's question ("why is the pump stuck at 40
percent, who set that" -> `command_source`). The gateway then answers from its own data and names the
points it used; no language model writes the answer. The router is small enough (about 1M parameters)
to run in C on the QNX gateway itself.

## Pre-registration (14 Nov 2026, before any training data, model or baseline)

- **Catalogue:** `catalog.json`, 10 tools (sha256 `1ff5bb06...eca66`).
- **Census (test only):** `census.jsonl`, 60 questions, 6 per tool, written in an operator's or
  maintainer's voice and worded away from the tool descriptions (sha256 `0519c7f7...bba35`, commit
  04e7811). It is read only by `route.py score`, once per pre-declared arm, after training.
- **Training data:** written after the census by the same author (Claude, in the session that built the
  gateway), with labels by the same author. Because one author wrote both, phrasing may leak between
  them; `route.py overlap` reports how many census questions share a word 3-gram with any training
  question (aggregate only).
- **Model (gate arm):** hashed word 1-2-grams and character 3-5-grams -> embedding bag (16,384 buckets x
  64) -> mean -> 64-unit ReLU layer -> 10 tools. About 1.05M parameters. Trained with softmax
  cross-entropy and Adam, fixed seed, fixed epochs chosen on a dev split of the training data only.
- **Baseline, measured first:** TF-IDF cosine between the question and each tool's name and
  description (no training).
- **Gates:** top-1 >= 80 % (48/60) and top-2 >= 90 % (54/60) on the census, reported with Wilson 95 %
  intervals. Failures and ties count as wrong.
- **Arguments** (which point, equipment or target) are not part of the router: the gateway matches names
  in the question against the point file deterministically.

### Amendments

- 14 Nov 2026: the first `route.py baseline` run crashed while writing its result (numpy integers are not
  JSON-serialisable) before printing any score; the partial `results/score-tfidf.json` was deleted and
  the baseline re-run once with the fix (`accuracy()` returns Python ints). No score was seen before.
- 14 Nov 2026, declared before any threshold was computed: the gateway (`gateway/askd`) runs the scored bag
  model unchanged, exported from the scored `model.npz` (no retraining). It answers with the top tool only
  when that tool's softmax probability is at least T; otherwise it names the top two tools and asks which
  is meant. T is chosen by `route.py threshold` on the dev split of the training data only (a model trained
  on the other 80 % for the same 5 epochs): the smallest T in 0.30, 0.35, ..., 0.90 for which at least 90 %
  of the dev questions it still answers are right. The census is not used for this and is not re-scored;
  44/60 stays the reported accuracy.
  - Result (same day): **no T reaches 90 %**. On the 60 dev questions the answered share stays at 64-71 %
    from T = 0.30 (59 answered) to T = 0.90 (41 answered): the model is about as confident when it is wrong
    as when it is right, so its probability cannot decide when to ask. `askd` therefore always answers with
    the top tool and names the second tool and both probabilities, so a reader (or an MCP client) can ask
    again; the threshold option stays off (`-t 0`) until an arm passes this test.
- 14 Nov 2026, catalogue gap (the catalogue is not edited; its hash is pre-registered): `energy_breakdown`
  promises a split into "pump, AHU fan and base load", but the plant has no meter on the AHU fan. The
  gateway answers with the site total, the pump's metered share and the rest "not metered separately",
  and does not estimate the fan.
- Exported model: `router-v1.qgr` (4,213,719 bytes, sha256 `181789a9...b49d7b`) from the scored
  `model.npz` (sha256 `518c1de7...a054a1ac`) with `route.py export`. The C router in `gateway/router.c`
  matches `route.py` on all 300 training questions and 10 odd strings (`route.py parity`, test
  `make -C gateway test-router`).

## On the gateway

`gateway/askd` runs `router-v1.qgr` in C (`gateway/router.c`, about 4 MB of weights) on the Raspberry Pi 4
and answers with the chosen tool from `/dev/bms`; see `host/mcp/README.md`
for the service and its MCP server. Which point, equipment or forecast target a question names is matched
deterministically (`gateway/askcore.c`), not by the model. That matching is checked by hand-written
questions in `gateway/test_askcore.c`, not by the census.

Non-ASCII letters: `route.py` lower-cases with Python's Unicode rules, `router.c` only A-Z. Both treat
every other character as a word separator, so they agree except for the few letters whose Python
lower-case form is ASCII (the Kelvin sign, dotted capital I).

## Results (14 Nov 2026, scored once per arm)

| Arm | Census top-1 | Census top-2 | Gates (48 / 54) |
| --- | --- | --- | --- |
| TF-IDF baseline (no training) | 24/60 (40 %, 95 % CI 29-53 %) | 33/60 (55 %, CI 43-67 %) | fail |
| Bag model, 1.05M parameters, 300 training questions, 5 epochs (chosen on dev: 38/60) | 44/60 (73 %, CI 61-83 %) | 48/60 (80 %, CI 68-88 %) | fail |

The trained router beats the baseline by 20 questions but misses both pre-registered gates. 36 of the
60 census questions share a word 3-gram with the training data (same author), so the true accuracy on
other people's questions may be lower. Wrong answers: `results/score-bag.json`. Any further arm (more
training data, another architecture) is declared here before it is scored.
