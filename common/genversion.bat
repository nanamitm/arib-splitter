@ECHO OFF
SETLOCAL

PUSHD "%~dp0"

SET nbMAJOR_PART=0
SET nbCOMMIT_PART=0
SET nbHASH_PART=00000
SET OLDVER=

:: check for git presence
CALL git describe >NUL 2>&1
IF ERRORLEVEL 1 (
    GOTO NOGIT
)

:: Get git-describe output
FOR /F "tokens=*" %%A IN ('"git describe --long --abbrev=5 HEAD"') DO (
  SET strFILE_VERSION=%%A
)

:: Split trailing -<commits>-g<hash> so hyphenated prerelease tags (e.g. v1.0.0-rc.1) work
SET "tmpVER=%strFILE_VERSION%"
:SPLIT_LOOP
FOR /F "tokens=1* delims=-" %%A IN ("%tmpVER%") DO (
  SET "prevPART=%lastPART%"
  SET "lastPART=%%A"
  SET "tmpVER=%%B"
)
IF DEFINED tmpVER GOTO SPLIT_LOOP
IF DEFINED prevPART SET "nbCOMMIT_PART=%prevPART%"
IF DEFINED lastPART SET "nbHASH_PART=%lastPART%"

:: strip the "g" off the hash
SET nbHASH_PART=%nbHASH_PART:~1%

:WRITE_VER

:: check if info changed, and write if needed
IF EXIST includes\version_rev.h (
    SET /P OLDVER=<includes\version_rev.h
)
SET NEWVER=#define LAV_VERSION_BUILD %nbCOMMIT_PART%
IF NOT "%NEWVER%" == "%OLDVER%" (
    :: swapped order to avoid trailing newlines
    > includes\version_rev.h ECHO %NEWVER%
)
GOTO :END

:NOGIT
echo Git not found
goto WRITE_VER

:END
POPD
ENDLOCAL
