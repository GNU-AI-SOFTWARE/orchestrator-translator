<!--
SPDX-License-Identifier: GPL-3.0-or-later
SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

This file is part of the Orchestrator Translator and is free software:
you can redistribute it and/or modify it under the terms of the GNU
General Public License as published by the Free Software Foundation,
either version 3 of the License, or (at your option) any later version.
-->

# CHANGELOG — Orchestrator Translator

Format « Keep a Changelog », versionnage sémantique. Les contrats gelés
de `SPEC.md` ne changent jamais silencieusement : toute évolution passe
par un bump de `version`.

## [0.2.2] — 2026-12-21

## [0.2.0] — 2026-12-08

### Fixed
- `netfs_get_dirents` rejette un index d'entrée négatif (lecture OOB) ; `io_readable` borné à 0 (underflow)
- parseur JSON : accumulation saturante, champs numériques validés (target/min/max/idle_timeout/shards/run_id...)
- `do_replay` : double unlock corrigé ; `do_canary` et le worker exécutent sous les bons locks (ordre eng.lock -> io_lock respecté, cancel_check en lecture atomique) ; le worker reçoit une copie heap du descripteur
- option `--no-autoscale` acceptée en fin de ligne ; options numériques validées (strtoll + bornes)

## [0.1.1] — 2026-11-22

## [Unreleased]

### Fixed
- `instio.c` : timeout de 30 s (poll + O_NONBLOCK) sur les lectures ET
  écritures des nœuds /llm<N> — un neurone mort ne bloque plus le thread
  de commandes indéfiniment (wedge de /orchestrate sous QEMU)
- bits +x restaurés sur les scripts shebang (hurd_vm.py, e2e-local.sh)

### Added
- `tests/e2e-env.sh` : les 8 tests e2e tournent aussi sur le host Linux
  (émulation des nœuds /orchestrate, /db, /llm1..32 par paires .in/.out
  pompées vers des moteurs stdio persistants + PostgreSQL jetable) —
  plus de SKIP hors VM ; `gnuai.sh`/`llm-say.sh` modes host


### Ajouté (post-0.1.2)

- **Phase 7.1 — collecte continue (e2e)** : `test_autolearn_e2e.sh`
  vérifie sur la VM Hurd que `autolearn://run-N` est archivé dans
  `training_data` (vrai /db PostgreSQL), que la dédup SHA-256 tient au
  second run identique, et que `conversation://run-N` est archivé.

- **Phase 6.2 — heartbeat** : nouvelle gauge
  `gnuai_heartbeat_timestamp` (temps unix de la dernière activité du
  moteur) dans `{"command": "metrics"}`.  Alerte Prometheus associée :
  `time() - gnuai_heartbeat_timestamp > 10` = nœud mort.

- **Fix race critique (VM)** : `conversation` et `shard` s'exécutent
  désormais sous `eng.lock` (comme les autres commandes) ; `eng.lock`
  devient un mutex **récursif** (`PTHREAD_MUTEX_RECURSIVE`) car les
  helpers internes (persist_scored_instances, autolearn_feedback,
  update_aggregator_state) le reprennent.  Sans ce verrou, la boucle
  multi-tours de `conversation` racait le worker de la file et tuait
  le translator par intermittence sur la VM (ESTALE « Resource lost »).

- **Phase 4.5 — world-agent v3 : budget de calcul** : `{"command":
  "agent", ..., "budget": N}` (octets, défaut 1 MiB, plafond 64 MiB,
  hors plage → `{"invalid": "budget"}`).  Le budget couvre tous les
  I/O LLM (prompts écrits + états lus) et les résultats d'outils de la
  session ; au dépassement la session s'arrête avec `"state":
  "budget_exceeded"` et la réponse rapporte `"budget"`/`"spent"`.
  Nouvelle métrique `gnuai_agent_budget_exceeded_total`.  Tests :
  `test_agent.sh` (budget 200 → budget_exceeded, budget 65536 → done,
  hors plage → invalid), `test_agent_e2e.sh` (commande sur le nœud +
  métrique), `test_engine` (select DESC).
- **Robustesse recovery (4.2)** : `orc_engine_recover` scanne désormais
  les runs les plus récents d'abord (`"order": "id DESC"`) — un run
  interrompu n'est plus noyé derrière > 128 runs d'historique.
- **Fix** : le bloc de métriques agent était en queue de `do_metrics`
  et tronqué par le cap du slot sur la VM ; il est émis en premier
  (comme les métriques canary).

- **Phase 4.4 — canary de modèles** : `{"command": "canary", "model":
  "/path/candidate.nn", "previous": "/path/current.nn", "threshold":
  0.05, "run": {...sonde...}}`.  Run baseline sur la flotte, sonde du
  modèle candidat sur 1 instance (1/N de la flotte online), score =
  1 - max|diff| sur les sorties (style A4) ; `promote` si score >= 1 -
  threshold (load du candidat sur toute la flotte), `rollback` auto
  sinon (restaure `previous`).  Décision journalisée en incident
  `canary-promote`/`canary-rollback`, les deux runs persistés.
  Métriques `gnuai_canary_promoted_total` / `gnuai_canary_rolled_back_total`.
  Fix incident : le slot metrics 2048 o était laissé à sa vieille
  longueur quand la sortie dépassait le cap.  Tests : `test_engine`
  127 checks, e2e VM `test_canary_e2e.sh` (vrais .nn, promote + rollback
  auto journalisés).

- **Phase 4.3 — autoscaling de la flotte `/llmN`** : `orc_instio.online`
  + `orc_instio_scale_to()` (settrans -a/-fg réels en node mode, comptage
  en dir mode ; mount tolérant au EBUSY).  Scale-up au submit
  (`ensure_online`, plafonné à `max`) ; scale-down paresseux sur les
  commandes de lecture après `idle_timeout` s idle (floor `min`).
  Commandes `{"command": "scale", "target": N}` et `{"command":
  "autoscale", "enabled": b, "min": m, "max": M, "idle_timeout": s}` ;
  options `--min-instances/--max-instances/--idle-timeout/--no-autoscale`.
  Statut gagne `"online"`, métriques `gnuai_fleet_online/min/max` et
  `gnuai_queue_len`.  Placement 4.1 désormais calculée sur la flotte
  ONLINE.  Tests : `test_engine` 116 checks, e2e VM `test_autoscale_e2e.sh`
  (32→4, 4→32 < 30 s, run 16 instances → online 16, idle → retour à 4).

- **Phase 4.2 — file FIFO persistée, priorités, annulation, reprise
  après crash** : `"priority": N` optionnel dans le descripteur
  (-99..99, défaut 0 ; priorité haute d'abord, FIFO dans une même
  priorité).  Nouvelles commandes `{"command": "queue"}` (liste des
  runs en attente) et `{"command": "cancel", "run_id": N}` (file :
  retiré + journalisé `incidents.kind="cancelled"` ; run live :
  annulation coopérative sondée entre instances par le scheduler,
  état final `"cancelled"`).  Le statut gagne `"queue_len"`.  À
  l'init, `orc_engine_recover()` reconstruit la file depuis `/db` :
  toute ligne `runs` sans ligne `run_instances` (soumis mais jamais
  terminé = crash mid-run) est re-enregistrée sous son id persisté et
  rejouée ; les runs annulés sont ignorés.  Tests : `test_engine.c`
  (98 checks), `test_orchestrate.sh` (contrat), e2e VM
  `test_queue_e2e.sh` (kill mid-run -> run rejoué, aucun trou).

- **Phase 4.1 — placement multi-nœuds** : options `--nodes N` / `--fleet M`
  (défaut 1 / 64), `orc_instio_set_nodes` / `orc_instio_set_fleet` /
  `orc_instio_per_node` / `orc_inst_node_of`.  Le scheduler place
  l'instance k en round-robin (`node = k % nodes`, `id` par nœud).  Le
  statut JSON gagne `"nodes": N`, `"node": k` par instance et un tableau
  final `"placement": [c0,...,cN-1]`.  Test e2e VM
  `test_multinode_e2e.sh` : 32 instances sur 4 nœuds → `[8,8,8,8]`,
  32/32 OK.

- **Phase 1.5 — sharding pipeline `.llm`** : `{"command": "shard"}` détecte
  le magic `LLM1` et découpe le transformer en pipeline sur /llm1..N
  (plages de blocs `llm slice`, hidden D=32 passé en %.9g, KV-cache par
  shard, dernier shard échantillonne).  En argmax, le décodage shardé est
  bit-identique au décodage local (test e2e VM `test_shard_llm_e2e.sh`).
  Nouveaux helpers wire : `orc_neuron_input_line9`, `orc_llm_parse_hidden`,
  `orc_llm_parse_next`.

- **C3 — sharding chaîné (phase E3)** : `{"command": "shard", "model", "shards", "run"}`
  découpe un `.nn` (v2/v3/v4/v5, v3 sparsique 64 bits) en slices contiguës
  jouées sur /llm1..N (`load` + `slice A:B` + `input`) ; les frontières ne
  tombent que derrière une couche ≤ ORC_MAX_INPUT (chaînage texte).  Le
  forward shardé == forward local à 1e-6 (test e2e VM
  `tests/test_shard_big_e2e.sh`, modèle 64,10^6,64,10^6,64,10 ≈ 2.56×10^8
  poids logiques sur 3 shards).

- **World-agent v1** : `{"command": "agent", "goal", "tools", "max_turns",
  "instance"}` — boucle bornée sur /llm<N>, allowlist d'outils exécutés
  en-process, run rejouable, transcript `agent://run-N`, métriques
  `gnuai_agent_runs_total` / `gnuai_agent_turns_total`
- **World-agent v2** : `"fleet": N` (vote majoritaire des lignes `Agent:`
  sur /llm1..N), `web_get` réel via le nœud /web (httpfs), `node_write`
  restreint à /tmp/gnuai-agent/
- **Sécurité** : échappement JSON de `where_col`/`where_val` dans les
  selects /db ; sérialisation des buffers statiques partagés entre thread
  worker et thread de commande (mutex `orc_db` + `eng.lock`)
- `history` porte désormais `run_id` ; `scripts/gnuai.sh` écrit en
  O_APPEND (les nœuds répondent EROFS à O_TRUNC)
- `tests/test_security.sh` : injection/robustesse du parser de commandes

### Ajouté

- **Versionnage itératif** : `scripts/release.sh iterate` (bump patch auto à
  chaque itération : 0.1.0 → 0.1.1 → 0.1.2 …, `--all` pour toute la pile),
  helper `scripts/version.sh` (`--next`, `--check`), doc `docs/VERSIONING.md`
  (section « Versionnage itératif »).

### Corrigé

- **`src/neuron.c` — lecture hors limites dans `orc_neuron_parse_outputs`** :
  `strtol`/`strchr`/`strtod` scannaient au-delà de `text_len` (ASan
  `global-buffer-overflow` reproduit via `tests/test_contract.c`, dont le
  littéral d'état fait 82 octets mais recevait une longueur de 90). Tous les
  scans sont désormais bornés par `text_len` ; le test utilise
  `sizeof state_text - 1` pour que la longueur ne puisse plus dériver.
- **`src/contract.c` — `atoi()` sur une suite de chiffres contrôlée** :
  comportement indéfini en cas de dépassement (confirmé sous UBSan) ;
  remplacé par une conversion bornée saturante, mêmes sémantiques
  d'acceptation.
- **`src/storage_db.c` — écriture d'un octet hors limites en mode pipe** :
  le NUL était écrit en `resp[total + r]` ; quand la réponse remplissait
  exactement `ORC_DB_RESP_MAX`, un octet dépassait du buffer. La lecture
  garde désormais toujours un octet pour le NUL.
- **Injection JSON via `topology`** : les champs texte étaient interpolés
  tels quels (`%s`) dans les lignes d'instruction `/db`
  (`orc_db_write_run`/`orc_db_write_instance`) et dans le JSON de statut
  (`build_status`, `src/orchestrate.c`) ; une topologie contenant `"`
  produisait du JSON invalide des deux côtés. Ajout de `put_json_str` /
  `json_escape`, vérifié de bout en bout avec un faux `/db` `dbexec:`
  (JSON validé par `json.loads`).
- **`src/scheduler.c`** : la valeur de retour de
  `orc_storage_json_vector` était ignorée — un rendu en échec aurait utilisé
  un buffer de pile non initialisé ; repli sur `null` désormais.
