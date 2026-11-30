@echo off
chcp 65001 >nul
title DynaTech — Parando Serviços
color 0C

echo.
echo ╔════════════════════════════════════════════════════════════════════╗
echo ║                   DynaTech — Parando Serviços                      ║
echo ╚════════════════════════════════════════════════════════════════════╝
echo.

set "BACKEND_DIR=%~dp0apps\backend"
cd /d "%BACKEND_DIR%"

if not exist "%BACKEND_DIR%\docker-compose.yml" (
    echo [ERRO] Arquivo apps\backend\docker-compose.yml não encontrado!
    goto erro
)

echo Encerrando containers Docker (dynatech-app e dynatech-db)...
docker-compose -f "%BACKEND_DIR%\docker-compose.yml" down

if %errorlevel% neq 0 (
    echo.
    echo [ERRO] Falha ao encerrar os containers Docker.
    goto erro
)

echo.
echo [OK] Todos os containers foram encerrados com sucesso!
goto fim_sucesso

:erro
echo.
echo [FALHA] Não foi possível encerrar todos os serviços.
echo.
pause
exit /b 1

:fim_sucesso
echo.
pause
exit /b 0
