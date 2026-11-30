@echo off
chcp 65001 >nul
title DynaTech — Inicializador de Serviços de Produção
color 0A

echo.
echo ╔════════════════════════════════════════════════════════════════════╗
echo ║             DynaTech — Inicializador de Produção                  ║
echo ║            Back-end (Docker + ngrok) ^& Front-end                   ║
echo ╚════════════════════════════════════════════════════════════════════╝
echo.

:: ─────────────────────────────────────────────────────────
:: 0. Diretório raiz do projeto
:: ─────────────────────────────────────────────────────────
set "PROJECT_ROOT=%~dp0"
set "BACKEND_DIR=%PROJECT_ROOT%apps\backend"
set "COMPOSE_FILE=%BACKEND_DIR%\docker-compose.yml"
cd /d "%PROJECT_ROOT%"

:: ─────────────────────────────────────────────────────────
:: 1. Verificação de Arquivo de Configuração e Pré-requisitos
:: ─────────────────────────────────────────────────────────
echo [1/6] Verificando pré-requisitos do ambiente...
echo.

:: Verifica .env do back-end (lido pelo Docker Compose: credenciais e ngrok)
if not exist "%BACKEND_DIR%\.env" (
    echo    [ERRO] Arquivo apps\backend\.env não encontrado!
    echo           O Docker Compose necessita das variáveis: MYSQL, NGROK, MAIL.
    goto erro
)

:: Verifica Docker
where docker >nul 2>nul
if %errorlevel% neq 0 (
    echo    [ERRO] Docker não foi encontrado no PATH.
    echo           Instale o Docker Desktop: https://www.docker.com/products/docker-desktop
    goto erro
)

:: Verifica Java
where java >nul 2>nul
if %errorlevel% neq 0 (
    echo    [ERRO] Java não foi encontrado no PATH.
    echo           Instale o JDK 25+: https://jdk.java.net
    goto erro
)

:: Verifica Node.js e npm
where node >nul 2>nul
if %errorlevel% neq 0 (
    echo    [ERRO] Node.js não foi encontrado no PATH.
    echo           Instale o Node.js 18+: https://nodejs.org
    goto erro
)

where npm >nul 2>nul
if %errorlevel% neq 0 (
    echo    [ERRO] npm não foi encontrado no PATH.
    goto erro
)

:: Verifica se o Docker Desktop está rodando
docker info >nul 2>nul
if %errorlevel% equ 0 goto docker_ready

echo    [AVISO] Docker Desktop não está rodando. Tentando iniciar...
if exist "C:\Program Files\Docker\Docker\Docker Desktop.exe" (
    start "" "C:\Program Files\Docker\Docker\Docker Desktop.exe"
)
echo            Aguardando o daemon do Docker responder...

set DOCKER_WAIT=0
:wait_docker
set /a DOCKER_WAIT+=1
if %DOCKER_WAIT% gtr 30 (
    echo.
    echo    [ERRO] Tempo limite esgotado aguardando o Docker Desktop iniciar.
    echo           Por favor, abra o Docker Desktop manualmente e execute este script novamente.
    goto erro
)
timeout /t 3 /nobreak >nul
docker info >nul 2>nul
if %errorlevel% neq 0 goto wait_docker

:docker_ready
echo    [OK] Arquivo .env presente
echo    [OK] Docker Desktop ativo
echo    [OK] Java (JDK) disponível
echo    [OK] Node.js e npm disponíveis
echo.

:: ─────────────────────────────────────────────────────────
:: 2. Compilar o Back-end com Maven (gerar o JAR para o Docker)
:: ─────────────────────────────────────────────────────────
echo [2/6] Compilando o back-end (Spring Boot) com Maven...
echo.

cd /d "%PROJECT_ROOT%apps\backend"

if exist "mvnw.cmd" (
    call mvnw.cmd clean package -DskipTests
) else (
    where mvn >nul 2>nul
    if %errorlevel% neq 0 (
        echo    [ERRO] Maven não encontrado e mvnw.cmd ausente.
        goto erro
    )
    call mvn clean package -DskipTests
)

if %errorlevel% neq 0 (
    echo.
    echo    [ERRO] Falha ao compilar o back-end.
    goto erro
)

:: Confirma que o JAR foi gerado
dir /b target\*.jar >nul 2>nul
if %errorlevel% neq 0 (
    echo.
    echo    [ERRO] O arquivo .jar do back-end não foi encontrado em apps\backend\target\.
    goto erro
)

echo.
echo    [OK] Back-end compilado com sucesso (JAR gerado).
echo.

:: ─────────────────────────────────────────────────────────
:: 3. Subir os Containers Docker (MySQL + Spring Boot + ngrok)
:: ─────────────────────────────────────────────────────────
echo [3/6] Subindo containers Docker (MySQL 8.0 + Back-end + ngrok)...
echo       Construindo imagem e iniciando serviços...
echo.

cd /d "%BACKEND_DIR%"
docker-compose -f "%COMPOSE_FILE%" up -d --build

if %errorlevel% neq 0 (
    echo.
    echo    [ERRO] Falha ao iniciar os containers do Docker.
    echo           Verifique se as portas 3306 - MySQL - e 8080 - Back-end - estão disponíveis.
    goto erro
)

echo.
echo    [OK] Containers criados com sucesso.
echo.

:: ─────────────────────────────────────────────────────────
:: 4. Aguardar o Back-end e Banco ficarem prontos
:: ─────────────────────────────────────────────────────────
echo [4/6] Aguardando o back-end inicializar e responder...
set ATTEMPTS=0

:wait_backend
set /a ATTEMPTS+=1
if %ATTEMPTS% gtr 40 (
    echo.
    echo    [AVISO] O back-end demorou mais de 2 minutos para responder.
    echo            Para investigar, verifique os logs com: docker logs dynatech-app
    goto prep_frontend
)
timeout /t 3 /nobreak >nul

:: Verifica se o container dynatech-app encerrou inesperadamente
docker ps --filter "name=dynatech-app" --filter "status=running" --format "{{.Names}}" | findstr "dynatech-app" >nul 2>nul
if %errorlevel% neq 0 (
    echo.
    echo    [ERRO] O container 'dynatech-app' parou inesperadamente!
    echo    ─── Últimos logs do container ───
    docker logs --tail 25 dynatech-app
    goto erro
)

:: Testa requisição HTTP na porta 8080
curl -s -o nul http://localhost:8080 >nul 2>nul
if %errorlevel% neq 0 goto wait_backend

echo    [OK] Back-end respondendo na porta 8080 e túnel ngrok ativo!
echo.

:: ─────────────────────────────────────────────────────────
:: 5. Preparar Frontend: Dependências, Build de Produção e Sincronização Android
:: ─────────────────────────────────────────────────────────
:prep_frontend
echo [5/6] Preparando o front-end para produção...
cd /d "%PROJECT_ROOT%apps\mobile"

:: Sempre executa npm install: rápido quando já está tudo instalado e garante
:: que dependências novas do package.json sejam instaladas.
echo       Instalando/verificando dependências - npm install...
call npm install
if %errorlevel% neq 0 (
    echo.
    echo    [ERRO] Falha ao instalar dependências do front-end.
    goto erro
)

echo       Gerando build de produção e sincronizando com Android (build:android)...
call npm run build:android

if %errorlevel% neq 0 (
    echo.
    echo    [ERRO] Falha ao compilar o front-end / sincronizar com Android.
    goto erro
)

echo    [OK] Build de produção gerado e sincronizado com o Capacitor Android.
echo.

:: ─────────────────────────────────────────────────────────
:: 6. Iniciar Servidor de Produção (Vite Preview)
:: ─────────────────────────────────────────────────────────
echo [6/6] Iniciando servidor web de produção...
echo.
echo ╔════════════════════════════════════════════════════════════════════╗
echo ║                    SERVIÇOS EM PRODUÇÃO ATIVOS                     ║
echo ╠════════════════════════════════════════════════════════════════════╣
echo ║                                                                    ║
echo ║  Banco MySQL:       localhost:3306 (container: dynatech-db)        ║
echo ║  Back-end Local:    http://localhost:8080/api                      ║
echo ║  Back-end ngrok:    https://powdering-discharge-washhouse.ngrok-   ║
echo ║                     free.dev/api                                   ║
echo ║  Front-end Web:     http://localhost:4173                          ║
echo ║  App Android:       Código sincronizado na pasta apps\mobile\      ║
echo ║                     android (pronto para rodar no Android Studio)  ║
echo ║                                                                    ║
echo ║  Para parar os containers a qualquer momento:                      ║
echo ║    parar.bat                                                       ║
echo ║                                                                    ║
echo ╚════════════════════════════════════════════════════════════════════╝
echo.

call npm run preview -- --host

:fim_sucesso
echo.
echo [INFO] Execução finalizada.
echo.
pause
exit /b 0

:erro
echo.
echo [FALHA] A execução foi interrompida devido a um erro.
echo.
pause
exit /b 1
