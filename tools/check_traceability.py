"""Validate executable references against a newly built full-application CTest inventory."""
import argparse
import ast
import fnmatch
import json
import pathlib
import re
import shutil
import subprocess


def check(plan, inventory, root):
    errors = []
    if plan.get('schema_version') != '2.0':
        errors.append('unsupported traceability schema_version')
    registered = {test['name']: test for test in inventory['tests']}
    ids = [row['requirement'] for row in plan['requirements']]
    if len(ids) != 15 or set(ids) != {f'FUNC-{n:02}' for n in range(1, 16)}:
        errors.append('requirements must contain FUNC-01 through FUNC-15 exactly once')
    count = 0
    for row in plan['requirements']:
        if not row.get('coverage_groups') or not row.get('executable_tests'):
            errors.append(f"{row['requirement']}: missing coverage/executable references")
        for ref in row['executable_tests']:
            count += 1
            label = f"{row['requirement']}: {ref}"
            if ref['kind'] == 'ctest':
                matches = [test for name, test in registered.items()
                           if fnmatch.fnmatchcase(name, ref['pattern'])]
                if not matches:
                    errors.append(f'{label}: no registered test matched')
                for test in matches:
                    command = test.get('command', [])
                    if not command or not (pathlib.Path(command[0]).is_file() or shutil.which(command[0])):
                        errors.append(f'{label}: executable is missing for {test["name"]}')
                continue
            path = root / ref['path']
            if not path.is_file() or root not in path.resolve().parents:
                errors.append(f'{label}: missing or out-of-repository test entry')
                continue
            text = path.read_text()
            if ref['kind'] in ('vitest', 'playwright'):
                suffix = '.test.ts' if ref['kind'] == 'vitest' else '.spec.ts'
                if not path.name.endswith(suffix) or not re.search(r'\b(?:it|test)(?:\.each)?\s*\(', text):
                    errors.append(f'{label}: no executable test declaration')
            elif ref['kind'] == 'python':
                tree = ast.parse(text, filename=str(path))
                if not any(isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)) and
                           node.name == ref['entry'] for node in tree.body):
                    errors.append(f'{label}: Python entry point does not exist')
                if '__name__' not in text or '__main__' not in text:
                    errors.append(f'{label}: no standalone script entry')
            else:
                errors.append(f'{label}: unknown reference kind')
        for evidence in row.get('native_evidence_refs', []):
            if evidence not in plan['native_evidence_sources']:
                errors.append(f"{row['requirement']}: unknown native evidence source {evidence}")
    if errors:
        raise ValueError('\n'.join(errors))
    return count, len(registered)


def main():
    parser = argparse.ArgumentParser()
    root = pathlib.Path(__file__).resolve().parents[1]
    parser.add_argument('--plan', type=pathlib.Path, default=root / 'quality/traceability.json')
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument('--build', type=pathlib.Path)
    source.add_argument('--ctest-json', type=pathlib.Path)
    args = parser.parse_args()
    if args.build:
        result = subprocess.run(['ctest', '--test-dir', str(args.build), '--show-only=json-v1'],
                                text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                timeout=60, check=True)
        inventory = json.loads(result.stdout)
    else:
        inventory = json.loads(args.ctest_json.read_text())
    try:
        count, registered = check(json.loads(args.plan.read_text()), inventory, root)
    except ValueError as error:
        parser.exit(1, f'Traceability validation failed:\n{error}\n')
    print(f'15 requirements, {count} executable references, {registered} registered tests checked')
    print('Coverage groups and external native evidence locations are separate from executable IDs; no test result is inferred.')


if __name__ == '__main__':
    main()
