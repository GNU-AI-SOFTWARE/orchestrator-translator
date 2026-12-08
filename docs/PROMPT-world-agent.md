<!--
SPDX-License-Identifier: GPL-3.0-or-later
SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

This file is part of the Orchestrator Translator and is free software:
you can redistribute it and/or modify it under the terms of the GNU
General Public License as published by the Free Software Foundation,
either version 3 of the License, or (at your option) any later version.
-->

# Prompt — Mode « world agent » (à implémenter DANS orchestrator-translator)

> Prompt à fournir tel quel à un agent de codage. Objectif : doter
> `/orchestrate` d'une commande `agent` qui transforme la pile GNU AI en
> un **agent « world agent »** : une boucle qui fait agir le LLM sur le
> système via des outils. Le LLM est **scriptable par un simple fichier
> `.sh` qui appelle directement les translators** — aucun démon, aucune
> API spéciale, aucun accès direct au modèle.

## 0. Règles de licence et de propriété intellectuelle (à respecter à la lettre)

- Le code produit doit être **100 % original**. L'inspiration vient des
  patterns d'agents de Mistral (boucle tool-calling / ReAct, schéma JSON
  de *function calling*) : les idées générales ne sont pas protégeables,
  **mais aucune ligne de code de Mistral (ou d'aucun autre projet) ne
  doit être copiée**, même « réécrite ».
- Tout fichier nouveau porte en en-tête :
  `SPDX-License-Identifier: GPL-3.0-or-later` (+ ligne
  `SPDX-FileCopyrightText`), comme tout le reste de l'arbre.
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
| `src/storage.h`, `src/storage_db.c` | persistance de la session agent dans `/db` |
| `src/scheduler.c/.h` | file FIFO existante : un `agent` soumis pendant un run actif est mis en file, jamais rejeté `busy` |
| `scripts/gnuai.sh` | **nouveau** : script GNU AI directement depuis les commandes des translators (voir §5) |
| `scripts/llm-say.sh` | **nouveau** : cas particulier `/llm<N>` de `gnuai.sh` (voir §4) |
| `tests/llm-stub.sh` | **nouveau** : LLM scripté pour les tests, en UN simple fichier qui touche directement aux fichiers du nœud translator (voir §6) |
| `tests/test_agent.sh`, `tests/test_agent_e2e.sh`, `tests/test_scriptable.sh` | tests d'acceptation (voir §6) |
| `SPEC.md`, `README.md`, `PLAN.md` | documenter la commande et le contrat |

**Interdit** : modifier les poids du modèle, lire le fichier `.nn`
directement, linker une bibliothèque du neuron-translator, ouvrir une
socket, ou introduire un démon/fichier espion dans l'orchestrateur.

## 2. Contrat de la commande (gelé, à implémenter tel quel)

Une ligne JSON par `write` sur `/orchestrate`, une ligne de réponse par
`read` (même protocole que les autres commandes) :

```json
{"command": "agent", "goal": "<texte 1..4096 caractères>",
 "tools": ["db_insert", "status"], "max_turns": 8, "instance": 1}
```

- `goal` : **obligatoire**, chaîne 1..4096 caractères.
- `tools` : optionnel, tableau de noms d'outils (sous-ensemble de
  l'allowlist §3), défaut = outils read-only + `db_insert`.
- `max_turns` : optionnel, entier 1..64, défaut 16.
- `instance` : optionnel, entier ≥ 1, défaut 1 → quel `/llm<N>` pilote.
- Toute violation → la réponse habituelle `{"invalid": "<reason>"}`.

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
  la transcription est archivée dans `training_data` avec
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
- `run {"descriptor": {...}}` → sous-run via la file FIFO (jamais rejeté `busy`).
- `replay {"run_id": N}`, `history {}`, `watch {}`, `status {}`, `metrics {}` → introspection read-only (handlers existants réutilisés).

Outil inconnu ou hors allowlist → `{"invalid": "..."}` ou `state: "error"` ;
jamais d'exécution.

## 4. Script-er le LLM : un simple fichier `.sh` appelle directement le translator

C'est l'interface de scriptage officielle du LLM. **Aucun démon, aucune
API spéciale** : un simple script fait deux appels POSIX sur le nœud monté
— `write` de la ligne de commande/entrée, `read` de l'état — exactement
comme `scripts/llm-say.sh` :

```sh
#!/bin/sh
# llm-say.sh — script the LLM through its translator node ONLY.
# usage: llm-say.sh /llm1 "texte du prompt"
node=$1; shift
if [ -e "$node/input" ]; then
    printf '%s\n' "$*" > "$node/input"   # entrée texte (phase 4) du nœud
else
    printf '%s\n' "$*" > "$node"         # ligne de commande sur le nœud
fi
cat "$node"                               # read de l'état
```

- Sur GNU/Hurd avec le neurone monté : `scripts/llm-say.sh /llm1 "question"`.
- En test (`dir:` transport) le « nœud » est la paire de fichiers
  `llm<N>.in` (commandes ajoutées) / `llm<N>.out` (état lu) : un simple
  script y fait `printf '%s\n' "$line" >> llm1.in` puis `cat llm1.out`.
  C'est exactement ce que fait `tests/llm-stub.sh`, UN fichier `.sh`
  autonome qui joue le LLM pour les tests — `test_agent.sh` ne fait que
  le lancer en arrière-plan.
- Le **prompt système détaillé envoyé au LLM à chaque tour** (rôle,
  monde des translators, contrat de sortie `{"tool": ...}` /
  `{"answer": ...}`, schémas des outils, règles de sécurité, exemple de
  session) est gelé dans **`prompts/world-agent.md`** — texte injecté tel
  quel, suivi de `Objectif : <goal>` et de la trace JSON.
- Conséquence pour l'agent : par tour, l'orchestrateur (a) construit le
  prompt texte (préambule `prompts/world-agent.md` + `goal` + trace, borné à `ORC_MAX_LINE`),
  (b) l'écrit en UNE ligne sur `/llm<instance>` via `orc_instio`,
  (c) **poll** l'état du nœud jusqu'au changement (timeout 5 s) — ce poll
  est ce qui permet à n'importe quel simple `.sh` de remplacer le LLM,
  (d) extrait la section `Agent:` de l'état et lit UNE ligne JSON :
  `{"tool": "<nom>", "args": {...}}` → exécute l'outil §3, résultat borné
  (≤ 64 Ko) dans la trace, tour suivant ; ou `{"answer": "<texte>"}` →
  `state: "done"`. Plafond `max_turns` → `state: "max_turns"`.
- Le codec texte (entrée 256 octets/position ; sortie = argmax sur 256
  logits) est le codec public de la phase 4 du neurone (`SPEC.md`
  neuron §2) ; le réécrire dans `src/agent.c` sans copier de code externe.

## 5. GNU AI scriptable directement depuis les commandes des translators

C'est la propriété centrale : **tout le projet se pilote en écrivant une
ligne de commande sur un nœud translator et en lisant la ligne de réponse**
— depuis n'importe quel simple fichier `.sh`, sans API spéciale :

| Nœud | Commande (une ligne écrite sur le nœud) | Réponse (read) |
|---|---|---|
| `/orchestrate` | descripteur de run, `{"command": "agent", "goal": ...}`, `status`, `result`, `history`, `metrics`, `replay`, … | trio JSON / ligne JSON |
| `/db` | `{"table": ..., "row": ...}` ou `{"select": ...}` | `{"ok": true, "id": N}`, lignes JSON |
| `/llm<N>` (+ `/input`) | ligne de commande / texte | état du neurone (`Output:`, `Agent:`) |
| `/web/<url>` | aucun (GET implicite) | contenu ; `…/status` pour le code HTTP |
| `/entrainement` | commandes du client `inference` | rapports d'entraînement |

Un simple `.sh` suffit — `scripts/gnuai.sh` est le driver générique :

```sh
scripts/gnuai.sh /orchestrate '{"command": "status"}'
scripts/gnuai.sh /orchestrate '{"command": "agent", "goal": "...", "max_turns": 8}'
scripts/gnuai.sh /db '{"table": "training_data", "row": {"source_url": "...", "content": "...", "checksum": "..."}}'
scripts/llm-say.sh /llm1 "question"        # cas particulier /llm<N>
```

(`gnuai.sh <node> '<commande>'` = `printf '%s\n' "$cmd" | tee "$node"` puis
`cat "$node"` ; en mode vérification hôte : `echo '<commande>' | gnuai.sh
--stdin src/orchestrator-translator --instances dir:inst --storage mem`.)

Le **world agent n'est qu'une de ces commandes** : `{"command": "agent"}`
sur `/orchestrate`, scriptable comme `status` ou un run. Côté HTTP,
`POST /agent` sur `gnuai-api` (même pattern que `POST /run`). Démo :
`scripts/agent-demo.sh`. Le test `tests/test_scriptable.sh` pilote toute
la pile (run, status, result, history, metrics, replay, /llm) uniquement
par commandes de nœuds, depuis un seul script `.sh`.

## 6. Tests à livrer / à faire passer (fournis dans cette PR)

- `tests/llm-stub.sh` — **le LLM scripté en un simple fichier `.sh`** :
  pour chaque nouvelle ligne N ajoutée à `llm<N>.in`, copie
  `replies/resp<N>` sur `llm<N>.out`. Aucun lien avec l'orchestrateur,
  que des appels directs aux fichiers du nœud translator.
- `tests/test_agent.sh` — hôte, tout POSIX, sans Hurd ni PostgreSQL :
  lance `tests/llm-stub.sh` en arrière-plan, transport `dir:` + `mem`.
  Scénarios : réponse en 1 tour ; 2 tours `db_insert` puis `answer`
  (assertions sur `state`, `turns`, ordre de la trace, lignes écrites sur
  `llm1.in`) ; plafond `max_turns` ; `goal` manquant / outil inconnu /
  `max_turns` > 64 → `{"invalid": ...}` ; `replay` du run agent ;
  **scriptabilité directe** : un simple `sh -c 'printf ... >> llm1.in; cat llm1.out'`
  pilote le nœud sans le stub. **Skip (77)** tant que `{"command": "agent"}`
  n'est pas implémenté.
- `tests/test_agent_e2e.sh` — VM Hurd QEMU (`GNUAI_VM_TEST=1` et
  `/orchestrate` monté, sinon skip 77) : commande via le nœud
  `/orchestrate` (avec `scripts/gnuai.sh`), `history`, `POST /agent`
  (loopback), et `scripts/llm-say.sh /llm1 "ping"` contre le vrai
  neurone monté.
- `tests/test_scriptable.sh` — **GNU AI scriptable directement depuis
  les commandes des translators** : un seul script `.sh` pilote run,
  status, result, history, metrics, replay sur `/orchestrate` et le
  nœud `/llm<N>`, uniquement par « une ligne écrite, une ligne lue ».
- `tests/Makefile.am` : enregistrer les scripts (`TESTS`, `EXTRA_DIST` :
  `test_agent.sh`, `test_agent_e2e.sh`, `test_scriptable.sh`, `llm-stub.sh`).
- `tests/fuzz.sh` : seeds `agent` (mutation du parser, 0 crash).
- `make check` doit rester vert (tests existants + nouveaux).

## 7. Critères d'acceptation

- [ ] `make check` vert sur hôte ; `tests/test_agent.sh` passe (plus de skip 77) et `tests/test_scriptable.sh` passe (GNU AI piloté uniquement par commandes de translators, depuis un simple `.sh`).
- [ ] E2E VM : `tests/test_agent_e2e.sh` passe avec `GNUAI_VM_TEST=1`, dont `llm-say.sh /llm1 "ping"`.
- [ ] Le LLM est scriptable par un simple `.sh` appelant directement le translator (`scripts/llm-say.sh`, `tests/llm-stub.sh`) — démontré par les tests, sans démon côté orchestrateur.
- [ ] Fuzz : 2000 mutations des commandes `agent`, 0 crash, rejets `invalid` propres.
- [ ] Aucune régression de perf (forward dense < 200 µs, run 32 < 10 s, seuils `docs/BENCHMARKS.md`).
- [ ] Reprise sur crash : `replay` rejoue la session agent.
- [ ] File FIFO : un `agent` soumis pendant un run actif → `{"state": "queued", "position": N}`.
- [ ] En-têtes GPL-3.0-or-later sur tout fichier nouveau ; **aucun code copié de Mistral ou d'ailleurs**.
- [ ] Aucun secret, aucune URL externe, aucune donnée personnelle dans code, tests ou logs.
- [ ] `SPEC.md` / `README.md` / `PLAN.md` à jour ; `docs/WORLD-AGENT.md` ajouté.

## 8. Interdictions

- Ne pas coder la boucle agent ailleurs que dans orchestrator-translator.
- Ne pas adresser le LLM autrement que par I/O POSIX sur le nœud translator monté (write/read) — scriptable par un simple `.sh`, pas par un démon interne.
- Ne pas copier de code de Mistral (ou autre) : inspiration conceptuelle seule.
- Ne pas exposer le bac à sable (pas de tunnel, pas d'écoute publique, pas d'egress).
- Ne pas casser les contrats gelés : trio JSON, protocoles `/db` et `/orchestrate`, `.nn` v2/v3/v4 chargeables, pas de mutation des poids en inférence.
- Ne pas committer de binaires, de clés, de `.env`.
