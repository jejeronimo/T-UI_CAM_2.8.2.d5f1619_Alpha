# Publie le dossier "publication" sur GitHub (jejeronimo/T-UI_CAM_2.8.2.d5f1619_Alpha).
# Lancer depuis PowerShell :  cd C:\dev\T-UI_CAM_2.8.2.d5f1619_Alpha\publication ; .\publier.ps1
# Git ouvrira une fenetre de connexion GitHub : tu te connectes toi-meme, rien n'est a copier.

$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot

$remote = "https://github.com/jejeronimo/T-UI_CAM_2.8.2.d5f1619_Alpha.git"

if (-not (Get-Command git -ErrorAction SilentlyContinue)) {
    Write-Host "Git n'est pas installe. Installe Git for Windows (https://git-scm.com/download/win) puis relance ce script." -ForegroundColor Red
    exit 1
}

if (-not (Test-Path ".git")) { git init -b main }

# Identite git (uniquement pour ce depot, si elle n'est pas deja configuree)
if (-not (git config user.name))  { git config user.name  (Read-Host "Nom a afficher sur les commits") }
if (-not (git config user.email)) { git config user.email (Read-Host "Adresse e-mail des commits (celle de ton compte GitHub, ou son adresse noreply)") }

git add .
$pending = git status --porcelain
if ($pending) {
    git commit -m "T-UI fork: Meshtastic 2.8.2.d5f1619, camera, gallery, voice, music, LoRa file transfer"
} else {
    Write-Host "Rien de nouveau a valider."
}

if (git remote) { git remote set-url origin $remote } else { git remote add origin $remote }

git branch -M main
git push -u origin main

Write-Host ""
Write-Host "Termine. Verifie : https://github.com/jejeronimo/T-UI_CAM_2.8.2.d5f1619_Alpha" -ForegroundColor Green
