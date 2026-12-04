#!/usr/bin/env python3
"""Verify JP IL2CPP and native-hook evidence against an installed GameAssembly.dll."""

import argparse
import hashlib
import json
import re
import struct
from pathlib import Path

JP_BUILD_ID = "jp-1.0"
JP_CLIENT_VERSION = "jp-pc-1.0.2"
JP_GAME_ASSEMBLY_SHA256 = "b5af96a0df164e246c9c5c89dd8b83ce7359f32d2a390e61681629a0f0eb244f"

JP_HOOKS = {
    "mapOutStuck": (
        "Azur.Gameplay.PlayerModule.MyPlayerPositionComponent.PlayerToOutStuck(System.Boolean)",
        "0x45A8EF0",
        "48 89 5c 24 10 4c 89 44 24 18 57 48 81 ec a0 00 00 00 80 3d bc f6 24 0d 00 0f b6 da 48 8b f9 75",
    ),
    "skillGet": (
        "Lens.Gameplay.Modules.BigWorld.SkillProperty.GetSkill(System.Int32,System.Boolean)",
        "0x18B2FD0",
        "48 89 6c 24 10 48 89 74 24 18 4c 89 4c 24 20 57 48 83 ec 20 80 3d 9e ef f1 0f 00 41 0f b6 f0 8b",
    ),
    "petSyncNormal": (
        "Lens.Gameplay.UI.PetData.SyncNormalPetInfo(Protocal.Cs.PetbaseInfo)",
        "0x3570BD0",
        "48 89 5c 24 18 48 89 54 24 10 48 89 4c 24 08 56 57 41 54 41 56 41 57 48 81 ec 80 00 00 00 4c 8b",
    ),
    "petSyncTrial": (
        "Lens.Gameplay.UI.PetData.SyncTrialPetInfo(Protocal.Cs.PetbaseInfo)",
        "0x3571730",
        "4c 89 44 24 18 48 89 54 24 10 48 89 4c 24 08 53 56 57 41 54 41 55 41 56 41 57 48 81 ec 90 00 00",
    ),
}

JP_PROFILE_INTEGERS = {
    "map.collisionMask": 2101249,
    "pickup.chest.direct.count": 1,
    "pickup.chest.direct.0": 67,
    "pickup.chest.classified.count": 3,
    "pickup.chest.classified.0": 0,
    "pickup.chest.classified.1": 75,
    "pickup.chest.classified.2": 100,
    "pickup.chest.worldType.count": 7,
    "pickup.chest.worldType.0": 18,
    "pickup.chest.worldType.1": 30,
    "pickup.chest.worldType.2": 32,
    "pickup.chest.worldType.3": 33,
    "pickup.chest.worldType.4": 34,
    "pickup.chest.worldType.5": 35,
    "pickup.chest.worldType.6": 52,
}


def parse_bytes(value: str) -> bytes:
    return bytes.fromhex(value)


def read_image(path: Path) -> tuple[bytes, list[tuple[int, int, int]]]:
    image = path.read_bytes()
    pe_offset = struct.unpack_from("<I", image, 0x3C)[0]
    if image[pe_offset : pe_offset + 4] != b"PE\0\0":
        raise ValueError(f"not a PE image: {path}")
    section_count = struct.unpack_from("<H", image, pe_offset + 6)[0]
    optional_size = struct.unpack_from("<H", image, pe_offset + 20)[0]
    section_offset = pe_offset + 24 + optional_size
    sections = []
    for index in range(section_count):
        offset = section_offset + index * 40
        virtual_size, virtual_address, raw_size, raw_offset = struct.unpack_from(
            "<IIII", image, offset + 8
        )
        sections.append((virtual_address, max(virtual_size, raw_size), raw_offset))
    return image, sections


def rva_bytes(image: bytes, sections: list[tuple[int, int, int]], rva: int, size: int) -> bytes:
    for virtual_address, span, raw_offset in sections:
        if virtual_address <= rva and rva + size <= virtual_address + span:
            offset = raw_offset + rva - virtual_address
            if offset + size > len(image):
                break
            return image[offset : offset + size]
    raise ValueError(f"RVA 0x{rva:X} is outside the image sections")


def candidate_by_id(candidates: list[dict], candidate_id: str) -> dict:
    matches = [candidate for candidate in candidates if candidate["id"] == candidate_id]
    if len(matches) != 1:
        raise ValueError(f"expected one {candidate_id} candidate, found {len(matches)}")
    return matches[0]


def verify_exact(image: bytes, sections: list[tuple[int, int, int]], rva: str, expected: str) -> None:
    actual = rva_bytes(image, sections, int(rva, 16), len(parse_bytes(expected)))
    if actual != parse_bytes(expected):
        raise ValueError(f"bytes do not match at RVA {rva}")


def verify_pattern(image: bytes, sections: list[tuple[int, int, int]], rva: str, pattern: str) -> None:
    tokens = pattern.split()
    actual = rva_bytes(image, sections, int(rva, 16), len(tokens))
    for offset, token in enumerate(tokens):
        if token != "??" and actual[offset] != int(token, 16):
            raise ValueError(f"pattern does not match at RVA {rva} + 0x{offset:X}")


def verify_identity(candidate: dict, digest: str) -> None:
    if candidate.get("clientVersion") != JP_CLIENT_VERSION:
        raise ValueError("JP profile client version is missing or incorrect")
    if candidate.get("sourceSha256") != digest or digest != JP_GAME_ASSEMBLY_SHA256:
        raise ValueError("JP profile SHA-256 does not match the supported GameAssembly.dll")


def verify_metadata_dump(dump_path: Path) -> None:
    dump = dump_path.read_text(encoding="utf-8-sig")
    lines = dump.splitlines()
    method_signatures = {
        0x45A8EF0: "PlayerToOutStuck(bool useTaskTransPoint = True)",
        0x18B2FD0: "GetSkill(int id, bool ignoreMapped = False)",
        0x3570BD0: "SyncNormalPetInfo(PetbaseInfo petBaseInfo)",
        0x3571730: "SyncTrialPetInfo(PetbaseInfo petBaseInfo)",
        0x1937C70: "OnExecuteDamageElement(DamageElementBase damageElement)",
    }
    for rva, signature in method_signatures.items():
        marker = re.compile(rf"// RVA: 0x{rva:X}(?:\s|$)", re.IGNORECASE)
        index = next((i for i, line in enumerate(lines) if marker.search(line)), None)
        if index is None or index + 1 == len(lines) or signature not in lines[index + 1]:
            raise ValueError(f"JP metadata does not map RVA 0x{rva:X} to {signature}")

    expected_enums = {
        "InteractType": {
            "Default": 0,
            "TransferPoint": 11,
            "chestEnemy": 67,
            "DirectSendMessage": 75,
            "BlueprintStep": 100,
            "InteractSetComplete": 10019,
        },
        "EWorldObjectType": {
            "PuzzleChestItem": 18,
            "Chest": 30,
            "ChestWooden": 32,
            "ChestSilver": 33,
            "ChestIron": 34,
            "ChestGold": 35,
            "ChestEnemies": 52,
        },
        "EPlayableType": {
            "Undefined": 0,
            "TaskPlay": 7,
            "TaskTrace": 27,
            "RunAwayLittleGal": 30,
            "FlightChase": 37,
        },
    }
    for enum_name, members in expected_enums.items():
        start = dump.find(f"public enum {enum_name} ")
        if start < 0:
            raise ValueError(f"JP metadata is missing enum {enum_name}")
        end = dump.find("\n}", start)
        body = dump[start:end]
        for name, value in members.items():
            declaration = rf"public const {enum_name}\s+{name}\s*=\s*{value};"
            if not re.search(declaration, body):
                raise ValueError(f"JP metadata enum {enum_name}.{name} is not {value}")
    if "private const int RectExitCollisionLayerMask = 2101249;" not in dump:
        raise ValueError("JP metadata collision mask does not match its profile value")


def verify_profile(
    profile_path: Path,
    battle_profile_path: Path,
    puzzle_profile_path: Path,
    game_assembly: Path,
    metadata_dump: Path | None,
) -> None:
    profile = json.loads(profile_path.read_text(encoding="utf-8"))
    battle_profile = json.loads(battle_profile_path.read_text(encoding="utf-8"))
    puzzle_profile = json.loads(puzzle_profile_path.read_text(encoding="utf-8"))
    image, sections = read_image(game_assembly)
    digest = hashlib.sha256(image).hexdigest()

    method_entry = candidate_by_id(profile["methodEntry"]["candidates"], "jp-1.0")
    hot_dispatch = candidate_by_id(profile["hotDispatch"]["candidates"], "jp-1.0")
    verify_identity(method_entry, digest)
    verify_identity(hot_dispatch, digest)
    if set(profile["hookBodies"]) != set(JP_HOOKS):
        raise ValueError("JP profile hook set is incomplete or has unexpected entries")

    entry = method_entry["evidence"]
    verify_exact(image, sections, entry["exportRva"], method_entry["exportBytes"])
    verify_exact(image, sections, entry["invokeRva"], method_entry["invokeBodyBytes"])
    verify_exact(image, sections, entry["dispatchRva"], method_entry["dispatchBodyBytes"])

    for name, proof in hot_dispatch.items():
        if name in {"id", "sourceFile", "sourceSha256", "clientVersion"}:
            continue
        verify_exact(image, sections, proof["rva"], proof["bytes"])

    for hook_name, candidates in profile["hookBodies"].items():
        expected_method, expected_rva, expected_bytes = JP_HOOKS[hook_name]
        hook = candidate_by_id(candidates, JP_BUILD_ID)
        verify_identity(hook, digest)
        if hook["requiresMethodInfo"] or hook["evidence"]["method"] != expected_method:
            raise ValueError(f"{hook_name} method identity or AOT ABI proof is invalid")
        if hook["evidence"]["rva"].lower() != expected_rva.lower():
            raise ValueError(f"{hook_name} RVA does not match JP metadata")
        if hook["bytes"].lower() != expected_bytes.lower():
            raise ValueError(f"{hook_name} bytes differ from the reviewed JP entry")
        verify_exact(
            image,
            sections,
            hook["evidence"]["rva"],
            hook["bytes"],
        )

    jp_integers = method_entry.get("integers")
    if not isinstance(jp_integers, dict) or {
        key: value.get("value") for key, value in jp_integers.items()
    } != JP_PROFILE_INTEGERS:
        raise ValueError("JP feature integer profile is incomplete or changed")

    battle_evidence = None
    for candidate in battle_profile["nativeEntries"]["damage"]:
        evidence = candidate.get("jpEvidence")
        if evidence is not None:
            battle_evidence = candidate, evidence
            break
    if battle_evidence is None:
        raise ValueError("Battle profile is missing JP damage-entry evidence")
    damage_entry, evidence = battle_evidence
    verify_identity(evidence, digest)
    if (
        evidence.get("id") != JP_BUILD_ID
        or damage_entry["requiresMethodInfo"]
        or evidence["rva"].lower() != "0x1937c70"
        or evidence["method"]
        != "Lens.Gameplay.Modules.BigWorld.AliveElementSystem.OnExecuteDamageElement(DamageElementBase)"
    ):
        raise ValueError("JP battle damage-entry ABI evidence is invalid")
    verify_pattern(image, sections, evidence["rva"], damage_entry["pattern"])

    puzzle_evidence = puzzle_profile.get("jpEvidence")
    if not isinstance(puzzle_evidence, dict):
        raise ValueError("Puzzle profile is missing JP build evidence")
    verify_identity(puzzle_evidence, digest)
    if (
        puzzle_evidence.get("id") != JP_BUILD_ID
        or puzzle_profile.get("excludedPlayableTypes") != [0, 7, 27, 30, 37]
        or puzzle_evidence.get("excludedPlayableTypes") != [0, 7, 27, 30, 37]
    ):
        raise ValueError("Puzzle profile values do not match the JP playable enum")
    if metadata_dump is not None:
        verify_metadata_dump(metadata_dump)

    print(f"JP profile matches {game_assembly} ({digest})")
    print("Runtime entry, hot dispatch, native hooks, battle entry, and feature values match")
    if metadata_dump is not None:
        print(f"JP method signatures and enum values match {metadata_dump}")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("game_assembly", type=Path)
    parser.add_argument(
        "--profile",
        type=Path,
        default=Path("src/features/il2cpp.compatibility.profile.json"),
    )
    parser.add_argument(
        "--battle-profile",
        type=Path,
        default=Path("src/features/battle.compatibility.profile.json"),
    )
    parser.add_argument(
        "--puzzle-profile",
        type=Path,
        default=Path("src/features/puzzle.compatibility.profile.json"),
    )
    parser.add_argument("--metadata-dump", type=Path)
    args = parser.parse_args()
    verify_profile(
        args.profile,
        args.battle_profile,
        args.puzzle_profile,
        args.game_assembly,
        args.metadata_dump,
    )


if __name__ == "__main__":
    main()
