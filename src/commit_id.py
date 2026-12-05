#!/usr/bin/env python3
#  Copyright 2018 The ANGLE Project Authors. All rights reserved.
#  Use of this source code is governed by a BSD-style license that can be
#  found in the LICENSE file.

# Generate commit.h with git commit hash.
#

import pathlib
import subprocess as sp
import sys
import os

usage = """\
Usage: commit_id.py position               - print commit position
       commit_id.py gen <output> [depfile] - generate commit.h"""


def grab_output(command, cwd):
    try:
        return sp.Popen(
            command, stdout=sp.PIPE, stderr=sp.DEVNULL, shell=True, cwd=cwd).communicate()[0].strip().decode('utf-8')
    except Exception:
        return ""


def get_git_dir(cwd):
    return grab_output('git rev-parse --git-dir', cwd)


def get_git_common_dir(cwd):
    return grab_output('git rev-parse --git-common-dir', cwd)


def get_commit_position(cwd):
    # Priority 1: GitHub Actions Environment Variable (Fastest, no git fetch needed)
    # GITHUB_RUN_NUMBER is a unique number for each run of a particular workflow 
    # in a repository, beginning at 1 for the repository's first run.
    github_run_num = os.environ.get('GITHUB_RUN_NUMBER')
    if github_run_num and github_run_num.isdigit():
        return github_run_num

    # Priority 2: Standard Git Command (For local development or non-GHA CI)
    count = grab_output('git rev-list HEAD --count', cwd)
    if count and count.isdigit():
        return count
    
    # Fallback
    return '0'


def does_git_dir_exist(cwd):
    ret = os.path.exists(os.path.join(cwd, '.git', 'HEAD'))
    # .git may be a file with a gitdir directive pointing elsewhere.
    if not ret and os.path.exists(os.path.join(cwd, '.git')):
        ret = 'true' == grab_output('git rev-parse --is-inside-work-tree', cwd)
    return ret


def unpack_ref(ref_file, ref_file_full_path, packed_refs_full_path):
    if not os.path.exists(packed_refs_full_path):
        return

    try:
        with open(packed_refs_full_path) as fin:
            refs_content = fin.read().strip()
            if not refs_content:
                return
            refs = refs_content.split('\n')

        # Strip comments
        refs = [ref.split(' ') for ref in refs if ref.strip() and len(ref.split(' ')) >= 2 and ref.strip()[0] != '#']

        # Parse lines (which are in the format <hash> <ref_file>) and find the input file
        matched_refs = [git_hash for (git_hash, file_path) in refs if file_path == ref_file]

        if matched_refs:
            git_hash = matched_refs[0]
            with open(ref_file_full_path, 'w') as fout:
                fout.write(git_hash + '\n')
    except Exception:
        pass


# Get the files that GN action target angle_commit_id depends on.
# If any of these files changed, the build system should rerun the commit_id.py
# script to regenerate the angle_commit.h
def get_git_inputs_and_maybe_unpack_ref(cwd):
    # check git extensions.refStorage type
    gitRefStorageType = grab_output('git config --get extensions.refStorage', cwd)
    isRefTableStorage = gitRefStorageType and gitRefStorageType == "reftable"
    
    git_dir_raw = get_git_dir(cwd)
    if not git_dir_raw:
        return []
        
    git_dir = os.path.normpath(os.path.join(cwd, git_dir_raw))
    head_file = os.path.join(git_dir, 'HEAD')
    ret = []
    
    # commit id should depend on angle's HEAD revision only if
    # extensions.refStorage = file.
    if not isRefTableStorage and os.path.exists(head_file):
        ret.append(head_file)
    
    git_common_dir_raw = get_git_common_dir(cwd)
    if not git_common_dir_raw:
        return ret
        
    git_common_dir = os.path.normpath(os.path.join(cwd, git_common_dir_raw))
    
    if not os.path.exists(head_file):
        return ret
    
    try:
        result = pathlib.Path(head_file).read_text().split()
    except Exception:
        return ret

    if len(result) >= 2 and result[0] == "ref:":
        # if the extensions.refStorage is reftable, add .git/reftable/tables.list as an input to gn action target
        if isRefTableStorage:
            reftable_path = os.path.join(git_common_dir, 'reftable', 'tables.list')
            if os.path.exists(reftable_path):
                ret.append(reftable_path)
        else:
            # if the extensions.refStorage is file, add loose ref file pointed by HEAD
            ref_file = result[1]
            ref_file_full_path = os.path.join(git_common_dir, ref_file)

            if not os.path.exists(ref_file_full_path):
                packed_refs_full_path = os.path.join(git_common_dir, 'packed-refs')
                unpack_ref(ref_file, ref_file_full_path, packed_refs_full_path)
            
            if os.path.exists(ref_file_full_path):
                ret.append(os.path.join(git_common_dir, ref_file))
    return ret


def main():
    if len(sys.argv) < 2:
        sys.exit(usage)

    operation = sys.argv[1]

    # Set the root of ANGLE's repo as the working directory
    aosp_angle_path = os.path.join(os.path.dirname('.'), 'external', 'angle')
    aosp = os.path.exists(aosp_angle_path)
    cwd = aosp_angle_path if aosp else os.path.join(
        os.path.dirname(os.path.abspath(__file__)), '..')
    git_dir_exists = does_git_dir_exist(cwd)

    if operation == 'position':
        print(get_commit_position(cwd))
        sys.exit(0)

    if len(sys.argv) < 3 or operation != 'gen':
        sys.exit(usage)

    output_file = sys.argv[2]
    depfile = sys.argv[3] if len(sys.argv) == 4 else None
    commit_id_size = 12
    commit_date = 'unknown date'
    
    # Initialize commit_id
    commit_id = os.environ.get('ANGLE_UPSTREAM_HASH')
    
    # Fallback to GITHUB_SHA if in Actions and no upstream hash
    if not commit_id:
        github_sha = os.environ.get('GITHUB_SHA')
        if github_sha and len(github_sha) >= commit_id_size:
            commit_id = github_sha[:commit_id_size]

    # Get from Git if possible
    if git_dir_exists and not commit_id:
        try:
            commit_id = grab_output('git rev-parse --short=%d HEAD' % commit_id_size, cwd)
            commit_date = grab_output('git show -s --format=%ci HEAD', cwd) or commit_date
        except:
            pass

    # Get Commit Position using the robust method (Env Var > Git Count)
    commit_position = get_commit_position(cwd)

    with open(output_file, 'w') as hfile:
        hfile.write('#define ANGLE_COMMIT_HASH "%s"\n' % (commit_id or "unknown hash"))
        hfile.write('#define ANGLE_COMMIT_HASH_SIZE %d\n' % commit_id_size)
        hfile.write('#define ANGLE_COMMIT_DATE "%s"\n' % commit_date)
        hfile.write('#define ANGLE_COMMIT_POSITION %s\n' % commit_position)

    if depfile:
        inputs = []
        if git_dir_exists:
            inputs = get_git_inputs_and_maybe_unpack_ref(cwd)
        with open(depfile, 'w') as f:
            f.write(output_file)
            f.write(': ')
            f.write(' '.join(os.path.relpath(p) for p in inputs))
            f.write('\n')


if __name__ == '__main__':
    main()
