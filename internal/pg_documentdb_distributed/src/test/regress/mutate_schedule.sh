#!/bin/bash
# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.


targetFile=$1
pg_version=$2
citus_major_version=${3:-0}
pg16_citus_major_version=${4:-$citus_major_version}

source="${BASH_SOURCE[0]}"

while [[ -h $source ]]; do
   scriptroot="$( cd -P "$( dirname "$source" )" && pwd )"
   source="$(readlink "$source")"

   # if $source was a relative symlink, we need to resolve it relative to the path where the
   # symlink file was located
   [[ $source != /* ]] && source="$scriptroot/$source"
done

scriptDir="$( cd -P "$( dirname "$source" )" && pwd )"

sed -i -e "s/!MAJOR_VERSION!/${pg_version}/g" $targetFile

if (( $pg_version >= 17 )); then
    sed -i -e "s/!PG17_OR_HIGHER!/_pg17/g" $targetFile
    sed -i -e "s/!PG16_17_OR_HIGHER!/_pg17/g" $targetFile
else
    sed -i -e "s/!PG17_OR_HIGHER!//g" $targetFile
fi

if (( $pg_version >= 16 )); then
    sed -i -e "s/!PG16_OR_HIGHER!/_pg16/g" $targetFile
    sed -i -e "s/!PG16_17_OR_HIGHER!/_pg16/g" $targetFile
else
    sed -i -e "s/!PG16_OR_HIGHER!//g" $targetFile
    sed -i -e "s/!PG16_17_OR_HIGHER!//g" $targetFile
fi


if (( $pg_version >= 18 )); then
    sed -i -e "s/!PG18_OR_HIGHER!/_pg18/g" $targetFile
else
    sed -i -e "s/!PG18_OR_HIGHER!//g" $targetFile
fi

if (( $citus_major_version >= 14 )); then
    sed -i -e "s/!CITUS_14_OR_HIGHER!/_citus14/g" $targetFile
else
    sed -i -e "s/!CITUS_14_OR_HIGHER!//g" $targetFile
fi

if (( $pg_version == 16 && $pg16_citus_major_version >= 14 )); then
    sed -i -e "s/!PG16_CITUS_14_OR_HIGHER!/_citus14/g" $targetFile
else
    sed -i -e "s/!PG16_CITUS_14_OR_HIGHER!//g" $targetFile
fi

# !PG16_OR_LOWER!: run the test only on pg<=16; drop the whole schedule line on pg>=17.
# Used for tests that depend on behavior only present in the citus build used for pg15/16.
if (( $pg_version >= 17 )); then
    sed -i -e "/!PG16_OR_LOWER!/d" $targetFile
else
    sed -i -e "s/!PG16_OR_LOWER!//g" $targetFile
fi


function ProcessMutateFile()
{
    local mutateFile=$1
    if [ -f $mutateFile ]; then
        cat $mutateFile | while read line 
        do
            sed -i -e "$line" $targetFile
        done
    else
        echo "No version specific mutation at $mutateFile. Skipping"
    fi
}

ProcessMutateFile "./test_mutate_${pg_version}"
ProcessMutateFile "$scriptDir/test_mutate_${pg_version}"

if [ "${DOCDB_ENABLE_ASAN:-}" == "true" ]; then
    ProcessMutateFile "./test_mutate_asan"
    ProcessMutateFile "$scriptDir/test_mutate_asan"
fi

if [ "${DOCDB_ENABLE_VALGRIND:-}" == "true" ]; then
    ProcessMutateFile "./test_mutate_valgrind"
    ProcessMutateFile "$scriptDir/test_mutate_valgrind"
fi
