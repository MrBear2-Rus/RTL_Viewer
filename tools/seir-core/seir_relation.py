#!/usr/bin/env python3
"""Phase-4 prototype: versioned many-to-many relations and ambiguity handling.

Relations are explicitly evidence-bearing; a relation never becomes a proof.
"""
from __future__ import annotations

from dataclasses import dataclass, field


class RelationError(ValueError):
    pass


class StaleMapping(RelationError):
    pass


class Ambiguous(RelationError):
    def __init__(self, candidates: list[str]):
        super().__init__("selection has multiple source candidates")
        self.candidates = candidates


@dataclass(frozen=True)
class RelationRecord:
    id: str
    artifact: str                 # synthesis artifact hash
    inputs: tuple[str, ...]       # SEIR expression IDs
    outputs: tuple[str, ...]      # netlist cell/bit IDs
    kind: str                     # lower | merge | split | duplicate | unknown
    evidence: str                 # ExactRecorded | SourceAttributed | Heuristic | Missing
    completeness: str             # complete | incomplete | unknown
    instance_path: tuple[str, ...] = ()
    parameters: tuple[tuple[str, str], ...] = ()
    cell_types: tuple[str, ...] = ()

    def to_json(self):
        return {"id": self.id, "artifact": self.artifact, "inputs": list(self.inputs),
                "outputs": list(self.outputs), "kind": self.kind,
                "evidence": self.evidence, "completeness": self.completeness,
                "instance_path": list(self.instance_path),
                "parameters": dict(self.parameters),
                "cell_types": list(self.cell_types)}


@dataclass
class RelationGraph:
    artifact: str
    relations: list[RelationRecord] = field(default_factory=list)

    def add(self, relation: RelationRecord) -> None:
        if relation.artifact != self.artifact:
            raise StaleMapping("relation belongs to another artifact")
        self.relations.append(relation)

    def mark_unknown(self, cell: str, reason: str = "no source relation") -> None:
        self.relations.append(RelationRecord(
            "unknown:" + cell, self.artifact, (), (cell,), "unknown", "Missing",
            "unknown", (), (("reason", reason),)))

    def require_editable(self, expr: str) -> RelationRecord:
        """Phase-6 admission: unique, complete, non-tech mapping only."""
        relations = [relation for relation in self.relations if expr in relation.inputs]
        if not relations:
            raise RelationError("no source relation for expression")
        if len(relations) > 1:
            raise Ambiguous([relation.id for relation in relations])
        relation = relations[0]
        if relation.kind in ("unknown", "eliminate"):
            raise RelationError("expression is eliminated/unknown after optimization")
        if relation.completeness not in ("complete", "complete_for_ports"):
            raise RelationError("mapping is incomplete")
        if relation.evidence == "Missing":
            raise RelationError("mapping evidence is missing")
        for cell_type in relation.cell_types:
            if cell_type.startswith("$lut") or cell_type.startswith("$_"):
                raise RelationError("technology cell mapping is read-only")
        return relation

    def unknown_cells(self) -> list[str]:
        return [relation.outputs[0] for relation in self.relations
                if relation.kind == "unknown" and relation.outputs]

    def resolve_cell(self, cell: str) -> list[str]:
        candidates: list[str] = []
        for relation in self.relations:
            if cell in relation.outputs:
                candidates.extend(relation.inputs)
        # Preserve order, remove duplicates.
        return list(dict.fromkeys(candidates))

    def require_unique(self, cell: str) -> str:
        candidates = self.resolve_cell(cell)
        if len(candidates) > 1:
            raise Ambiguous(candidates)
        if not candidates:
            raise RelationError("no source relation for cell")
        return candidates[0]

    def invalidate(self, current_artifact: str) -> None:
        if current_artifact != self.artifact:
            raise StaleMapping("artifact hash changed; mapping is stale")

    def to_json(self):
        return {"artifact": self.artifact,
                "relations": [relation.to_json() for relation in self.relations]}


def shared_merge(artifact: str, cell: str, exprs: tuple[str, ...],
                 evidence: str = "SourceAttributed",
                 completeness: str = "incomplete",
                 instance_path: tuple[str, ...] = (),
                 parameters: dict[str, str] | None = None) -> RelationGraph:
    """Two source expressions optimized into one cell (e.g. y=a+b; z=a+b)."""
    graph = RelationGraph(artifact)
    graph.add(RelationRecord("shared:" + cell, artifact, exprs, (cell,), "merge",
                             evidence, completeness, instance_path,
                             tuple(sorted((parameters or {}).items()))))
    return graph
