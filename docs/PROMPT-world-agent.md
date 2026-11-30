<!--
SPDX-License-Identifier: AGPL-3.0-or-later
SPDX-FileCopyrightText: 2026 Claire Ivanenka <claire@gnu-ai.org>

This file is part of the Orchestrator Translator and is free software:
you can redistribute it and/or modify it under the terms of the GNU
Affero General Public License as published by the Free Software Foundation,
either version 3 of the License, or (at your option) any later version.
-->

# Prompt — Mode « world agent » (à implémenter DANS orchestrator-translator)

> Prompt à fournir tel quel à un agent de codage. Objectif : doter
> `/orchestrate` d'une commande `agent` qui transforme la pile GNU AI en
> un **agent « world agent »** : une boucle qui fait agir le LLM sur le
> système via des outils, le LLM n'étant **scriptable que par
> l'intermédiaire des translators** (I/O POSIX sur les nœuds montés).

## 0. Règles de licence et de propriété intellectuelle (à respecter à la lettre)

- Le code produit doit être **100 % original**. L'inspiration vient des
  patterns d'agents de Mistral (boucle tool-calling / ReAct, schéma JSON
  de *function calling*) : les idées générales ne sont pas protégeables,
  **mais aucune ligne de code de Mistral (ou d'aucun autre projet) ne
  doit être copiée**, même « réécrite ».
- Tout fichier nouveau porte en en-tête :
  `SPDX-License-Identifier: AGPL-3.0-or-later` (+ ligne
  `SPDX-FileCopyrightText`). L'arbre existant est en GPL-3.0-or-later ;
  AGPL-3.0 est compatible avec GPLv3, la combinaison reste valide.
- Aucun secret (clé, token, `.env`) dans le code, les tests ou les logs.
- Aucun trafic réseau hors boucle locale / VM (pas de tunnel, pas
  d'écoute publique, pas d'egress externe).

## 1. Où va le code (décision d'architecture figée)

Le world agent est codé **dans orchestrator-translator uniquement** :

| Fichier | Rôle |
|---|---|
| `src/contract.h` | ajouter `ORC_CMD_AGENT` à `enum orc_command` |
| `src/parse.c` | parser la commande `agent` (mêmes style et bornes que `watch`/`autolearn`, lignes ~131-139 et ~270) |
| `src/orchestrate.c` | dispatcher la commande (zone de dispatch près de `status`, ~ligne 1169) vers le moteur agent |
| `src/agent.c`, `src/agent.h` | **nouveau** : la boucle agent, les outils, la trace |
| `src/instio.c/.h` | transport **inchangé** : le agent parle aux instances UNIQUEMENT via `orc_instio` (`node:/llm` en Hurd, `dir:<path>` en test) |
| `src/neuron.c/.h` | formats wire existants (`orc_neuron_input_line`, `orc_neuron_parse_outputs`) |
| `src/storage.h`, `src/storage_db.c` | persistance de la session agent dans `/db` (`storage_write_run`, `storage_write_training`, …) |
| `src/scheduler.c/.h` | file FIFO existante : un `agent` soumis pendant un run actif est mis en file, jamais rejeté `busy` |
| `SPEC.md`, `README.md`, `PLAN.md` | documenter la commande et le contrat |
| `tests/test_agent.sh`, `tests/test_agent_e2e.sh` | tests d'acceptation fournis (voir §6) |
| `tests/Makefile.am`, `tests/fuzz.sh` | enregistrer les tests et les seeds fuzz |

**Interdit** : modifier les poids du modèle, lire le fichier `.nn`
directement, linker une bibliothèque du neuron-translator, ouvrir une
socket. Le LLM n'est adressé **que** par `write`/`read` POSIX sur le nœud
`/llm<N>` monté (via `orc_instio`) : c'est ce qui rend le LLM scriptable
par les translators — n'importe quel processus qui append sur
`llm<N>.in` et réécrit `llm<N>.out` (mode `dir:`) peut remplacer le LLM,
ce que fait exactement `tests/test_agent.sh`.

## 2. Contrat de la commande (gelé, à implémenter tel quel)

Une ligne JSON par `write` sur `/orchestrate`, une ligne de réponse par
`read` (même protocole que les autres commandes) :

```json
{"command": "agent", "goal": "<texte 1..4096 caractères>",
 "tools": ["db_insert", "status"], "max_turns": 8, "instance": 1}
```

- `goal` : **obligatoire**, chaîne 1..4096 caractères.
- `tools` : optionnel, tableau de noms d'outils (sous-ensemble de
  l'allowlist §3), défaut = tous les outils en lecture seule + `db_insert`.
- `max_turns` : optionnel, entier 1..64, défaut 16.
- `instance` : optionnel, entier ≥ 1, défaut 1 → quel `/llm<N>` pilote.
- Toute violation → la réponse habituelle `{"invalid": "<reason>"}`
  (`ORC_INVALID_FIELD` / `ORC_INVALID_TYPE` / `ORC_INVALID_VALUE`).

Réponse (une ligne JSON) :

```json
{"run_id": 7, "state": "done",
 "agent": {"goal": "...", "instance": 1, "turns": 3,
   "trace": [{"turn": 1, "sent": "<texte envoyé au nœud>",
              "received": "<ligne lue>",
              "action": {"tool": "db_insert", "args": {...}},
              "result": {...}}],
   "answer": "texte final"}}
```

- `state` : `"done"` (réponse `answer` reçue), `"max_turns"` (plafond
  atteint sans answer), `"error"` (échec d'outil, champ `"error"`).
- Chaque tour est persisté dans `/db` avant exécution de l'outil
  (reprise sur crash via `{"command": "replay", "run_id": N}` existant) ;
  la transcription complète est archivée dans `training_data` avec
  `source_url = "agent://run-<N>"` (même pattern que `conversation://`).
- Métriques E5 : ajouter `gnuai_agent_runs_total` et
  `gnuai_agent_turns_total` à `{"command": "metrics"}`.

## 3. Outils exposés au LLM (exécutés côté orchestrateur, un par tour)

L'agent n'exécute **aucun shell** et n'accède à **aucun fichier arbitraire**.
Allowlist (schéma JSON strict, args bornés par `ORC_MAX_LINE`) :

- `node_read {"node": "/llm2"}` → état du nœud (read POSIX sur le translator monté).
- `node_write {"node": "/llm2", "line": "..."}` → append d'une ligne de commande sur un autre nœud.
- `db_select {"table": "...", "filter": {...}}` → via `storage_read`.
- `db_insert {"table": "...", "row": {...}}` → via `storage_write_*`.
- `web_get {"url": "http://..."}` → GET uniquement, via la mécanique
  `fetch` existante, boucle locale/VM seulement.
- `run {"descriptor": {...}}` → soumet un sous-run via la file FIFO (jamais de rejet `busy`).
- `replay {"run_id": N}`, `history {}`, `watch {}`, `status {}`, `metrics {}` → introspection read-only, en réutilisant les handlers existants.

Outil inconnu ou hors allowlist → `{"invalid": "..."}` ou `state: "error"`
selon le moment ; jamais d'exécution.

## 4. Protocole textuel agent ⇄ nœud /llm (scriptable via le translator)

Par tour, l'orchestrateur :

1. construit le prompt texte (préambule système + `goal` + trace JSON des
   tours précédents), borné à `ORC_MAX_LINE` ;
2. l'écrit en **une ligne** sur `/llm<instance>` via `orc_instio`
   (append sur `llm<N>.in` en mode `dir:`) — le neurone phase 4 vectorise
   ce texte (`inf_text_to_vector`, couche d'entrée 256, un octet par
   position) ;
3. **poll** l'état du nœud (read sur `llm<N>.out` / read du nœud) jusqu'à
   ce que le texte change ou timeout (5 s, retenter) — ce polling rend le
   LLM remplaçable par un script (les tests l'utilisent) ;
4. extrait la section `Agent:` de l'état et lit **une ligne JSON** :
   - appel d'outil : `{"tool": "<nom>", "args": {...}}` → exécuter
     l'outil §3, résultat borné (≤ 64 Ko) ajouté à la trace, tour suivant ;
   - réponse finale : `{"answer": "<texte>"}` → `state: "done"`, fin.
5. si le plafond `max_turns` est atteint → `state: "max_turns"`.

Le décodage vectoriel→texte (sortie 256 logits/octet, argmax glouton) est
le codec public de la phase 4 du neurone ; le réécrire dans
`src/agent.c` en suivant `SPEC.md` (neuron) section 2, sans copier de
code externe.

## 5. « GNU AI scriptable »

- Côté hôte (vérification) : la commande `agent` fonctionne sur le
  binaire stdio exactement comme `run`/`status` :
  `echo '{"command": "agent", "goal": "..."}' | src/orchestrator-translator --instances dir:inst --storage mem`
- Côté Hurd : `echo '{"command": "agent", ...}' | tee /orchestrate` puis `cat /orchestrate`.
- Côté HTTP : ajouter `POST /agent` au binaire `gnuai-api`
  (httpfs-translator, même pattern que `POST /run` : le corps EST la
  commande, la réponse du nœud est renvoyée en `application/json`).
- Démo : `scripts/agent-demo.sh` montre les trois façons de script-er.

## 6. Tests à livrer / à faire passer (fournis dans cette PR)

- `tests/test_agent.sh` — hôte, tout POSIX, sans Hurd ni PostgreSQL :
  LLM **scripté par les translators** (processus d'arrière-plan qui lit
  `llm1.in` et réécrit `llm1.out`), transport `dir:` + `mem`. Scénarios :
  réponse en 1 tour ; scénario 3 tours avec `db_insert` puis `answer`
  (assertions sur `state`, `turns`, ordre de la trace, lignes écrites
  sur `llm1.in`) ; plafond `max_turns` → `"max_turns"` ; `goal` manquant
  et outil inconnu → `{"invalid": ...}` ; `replay` du run agent.
  **Skip (77)** tant que `{"command": "agent"}` n'est pas implémenté.
- `tests/test_agent_e2e.sh` — VM Hurd QEMU uniquement (`GNUAI_VM_TEST=1`
  et `/orchestrate` monté, sinon skip 77) : commande via le nœud
  `/orchestrate` et via `POST /agent` de `gnuai-api` (si `GNUAI_API_PORT`),
  run archivé dans `/db` (`training_data`, `agent://run-N`).
- `tests/Makefile.am` : ajouter les deux scripts à `TESTS` et `EXTRA_DIST`.
- `tests/fuzz.sh` : seeds `agent` ajoutés (mutation du parser, 0 crash).
- `make check` doit rester vert (26 tests existants + nouveaux).

## 7. Critères d'acceptation

- [ ] `make check` vert sur hôte ; `tests/test_agent.sh` passe (plus de skip 77).
- [ ] E2E VM : `tests/test_agent_e2e.sh` passe avec `GNUAI_VM_TEST=1`.
- [ ] Fuzz : 2000 mutations des commandes `agent`, 0 crash, rejets `invalid` propres.
- [ ] Aucune régression de perf (forward dense < 200 µs, run 32 < 10 s, seuils `docs/BENCHMARKS.md`).
- [ ] Reprise sur crash : tuer le translator mid-agent, `replay` rejoue la session (couvert comme A3/test_pg.sh).
- [ ] La file FIFO gère un `agent` soumis pendant un run actif (`{"state": "queued", "position": N}`).
- [ ] En-têtes AGPL-3.0-or-later sur tout fichier nouveau ; **aucun code copié de Mistral ou d'ailleurs**.
- [ ] Aucun secret, aucune URL externe, aucune donnée personnelle dans code, tests ou logs.
- [ ] `SPEC.md` / `README.md` / `PLAN.md` à jour ; `docs/WORLD-AGENT.md` (schéma de la boucle + des outils + sécurité) ajouté.

## 8. Interdictions

- Ne pas coder la boucle agent ailleurs que dans orchestrator-translator.
- Ne pas adresser le LLM autrement que par I/O POSIX sur le nœud translator monté.
- Ne pas copier de code de Mistral (ou autre) : inspiration conceptuelle seule.
- Ne pas exposer le bac à sable (pas de tunnel, pas d'écoute publique, pas d'egress).
- Ne pas casser les contrats gelés : trio JSON, protocoles `/db` et `/orchestrate`, `.nn` v2/v3/v4 chargeables, pas de mutation des poids en inférence.
- Ne pas committer de binaires, de clés, de `.env`.
