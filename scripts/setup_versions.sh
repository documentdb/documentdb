#!/bin/bash
# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.


# fail if trying to reference a variable that is not set.
set -u
# exit immediately if a command exits with a non-zero status
set -e

# declare all the versions of dependencies
LIBBSON_VERSION=1.28.0

# This maps to REL_19_0:5c839a2a08b9b87a349be97371fac6c5a2873b10
POSTGRES_19_REF="REL_19_0"

# This maps to REL_18_7:f5c41f6681c910b3f69951bf6fb97c6d74605d25
POSTGRES_18_REF="REL_18_7"

# This maps to REL_17_12:702b3dc86d35bcc08c8e23cffa3c4d9fe9d32c85
POSTGRES_17_REF="REL_17_12"

# This maps to REL_16_16:c0534eb02de050ac1035ad7b3ad7c3f02980f153
POSTGRES_16_REF="REL_16_16"

# This maps to REL_15_20:6a84c5137e820f46f0123276f546eec5b9a56e70
POSTGRES_15_REF="REL_15_20"

# This contains the fix for supporting extended stats on expressions.
# This is commit 6e74a124ef5ca8104c8dab5bbcd742efc8af8eff
CITUS_12_VERSION=v12.1.18
# Citus v14.2.0.
CITUS_14_2_VERSION=58702e722c6efbae45e3cade885b476e4fddc7e1
# Citus v14.3.0.
CITUS_14_3_VERSION=b960093dd67db2634778a807b414cab1cde2ffe2
# This is commit 94c54d66c241023b4233bf4572cac6f2ed88c229
CITUS_14_4_VERSION=v14.4.1

# This is commit 6a065fd8dfb280680304991aa30d7f72787fdb04
RUM_VERSION=1.3.14
# This is commit 5cedfa472ccc83567aa23ec645925ed8489a7797
PG_CRON_VERSION=v1.6.8

# This is commit 778dacf20c07caf904557a88705142631818d8cb
PGVECTOR_VERSION=v0.8.1

# This is commit 8ee86c96f0fd72390f890aa8a336fda6d3ab4c6c
PGVECTOR_PG19_VERSION=v0.8.6

POSTGIS_PG19_VERSION=3.7.0
POSTGIS_VERSION=3.6.0
INTEL_DECIMAL_MATH_LIB_VERSION=applied/2.0u3-1
PCRE2_VERSION=10.49
UNCRUSTIFY_VERSION=uncrustify-0.68.1

function GetPostgresSourceRef()
{
  local pgVersion=$1
  if [ "$pgVersion" == "19" ]; then
    echo $POSTGRES_19_REF
  elif [ "$pgVersion" == "18" ]; then
    echo $POSTGRES_18_REF
  elif [ "$pgVersion" == "17" ]; then
    echo $POSTGRES_17_REF
  elif [ "$pgVersion" == "16" ]; then
    echo $POSTGRES_16_REF
  elif [ "$pgVersion" == "15" ]; then
    echo $POSTGRES_15_REF
  else
    echo "Invalid PG Version specified $pgVersion";
    exit 1;
  fi
}

function GetCitusVersion()
{
  local citusVersion=$1
  if [ "$PGVERSION" == "17" ] || [ "$PGVERSION" == "18" ]; then
    echo $CITUS_14_4_VERSION
  elif [ "$citusVersion" == "14.4" ] || [ "$citusVersion" == "v14.4" ] || [ "$citusVersion" == "$CITUS_14_4_VERSION" ]; then
    echo $CITUS_14_4_VERSION
  elif [ "$citusVersion" == "14.3" ] || [ "$citusVersion" == "v14.3" ] || [ "$citusVersion" == "$CITUS_14_3_VERSION" ]; then
    echo $CITUS_14_3_VERSION
  # 14 and v14.0 are legacy aliases that resolve to the 14.2 line.
  elif [ "$citusVersion" == "14.2" ] || [ "$citusVersion" == "v14.2" ] || [ "$citusVersion" == "14" ] || [ "$citusVersion" == "v14.0" ] || [ "$citusVersion" == "$CITUS_14_2_VERSION" ]; then
    echo $CITUS_14_2_VERSION
  # allow the caller to specify the version as 12 or v12.1 or v12.1.6 or v12.1.14
  elif [ "$citusVersion" == "12" ] || [ "$citusVersion" == "v12.1" ] || [ "$citusVersion" == "$CITUS_12_VERSION" ]; then
    echo $CITUS_12_VERSION
  else
    echo "Invalid Citus version specified $citusVersion. Please use $CITUS_12_VERSION, $CITUS_14_2_VERSION, $CITUS_14_3_VERSION, or $CITUS_14_4_VERSION."
    exit 1  
  fi
}

function GetRumVersion()
{
  echo $RUM_VERSION
}

function GetLibbsonVersion()
{
  echo $LIBBSON_VERSION
}

function GetPgCronVersion()
{
  echo $PG_CRON_VERSION
}

function GetPgVectorVersion()
{
  if [ "$PGVERSION" == "19" ]; then
    echo $PGVECTOR_PG19_VERSION
  else
    echo $PGVECTOR_VERSION
  fi
}

function GetIntelDecimalMathLibVersion()
{
  echo $INTEL_DECIMAL_MATH_LIB_VERSION
}

function GetPcre2Version()
{
  echo $PCRE2_VERSION
}

function GetPostgisVersion()
{
  if [ "$PGVERSION" == "19" ]; then
    echo $POSTGIS_PG19_VERSION
  else
    echo $POSTGIS_VERSION
  fi
}

function GetUncrustifyVersion()
{
  echo $UNCRUSTIFY_VERSION
}