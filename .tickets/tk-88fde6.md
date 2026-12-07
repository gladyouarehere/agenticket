---
id: tk-88fde6
type: improvement
status: done
priority: medium
title: Simplify swarm harness, model and reasoning selection
created_at: 2026-12-07T00:20:17Z
updated_at: 2026-12-07T00:22:59Z
created_by: maintainer
depends_on:
---

Select built-in harnesses directly with optional model and reasoning level. Shuffle selections and wait for new work by default. Update CLI help, usage examples and integration coverage.

## Log
- 2026-12-07T00:20:17Z [maintainer] created
- 2026-12-07T00:20:22Z [maintainer] claimed (ttl=1h)
- 2026-12-07T00:22:59Z [maintainer] done: Implemented in 798d6f2. make test passed, including native argument mappings for all four harnesses, shuffled model rotation, default waiting and queue draining.
