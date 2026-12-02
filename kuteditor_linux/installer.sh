#!/bin/bash
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR" || exit 1

OPT_WHISPER="OFF"
OPT_KUTPOD="OFF"

cat << 'BANNER'
  _  __     _   _____    _ _ _             
 | |/ /   _| |_| ____|__| (_) |_ ___  _ __ 
 | ' / | | | __|  _| / _` | | __/ _ \| '__|
 | . \ |_| | |_| |__| (_| | | || (_) | |   
 |_|\_\__,_|\__|_____\__,_|_|\__\___/|_|   
        [ BUILD DE PRODUCCIÓN ]
BANNER
echo ""
echo "Configuración fija de producción:"
echo "- Whisper: $OPT_WHISPER"
echo "- KutPod:  $OPT_KUTPOD"
echo ""

# Sincronizar la versión de PKGBUILD con CMakeLists.txt antes de compilar
if [ -f "PKGBUILD" ] && [ -f "CMakeLists.txt" ]; then
    PKGBUILD_VER=$(grep -E "^pkgver=" PKGBUILD | cut -d= -f2 | tr -d '"' | tr -d "'")
    if [ -n "$PKGBUILD_VER" ]; then
        echo "Sincronizando versión de PKGBUILD ($PKGBUILD_VER) con CMakeLists.txt..."
        sed -i -E "s/(project\(kuteditor VERSION )[0-9.]+( LANGUAGES C CXX)/\1$PKGBUILD_VER\2/g" CMakeLists.txt
    fi
fi

# Limitar hilos de compilación para evitar quedarse sin RAM (aprox. 3GB por hilo)
NUM_JOBS=2
if [ -f /proc/meminfo ]; then
    TOTAL_RAM=$(grep MemTotal /proc/meminfo | awk '{print $2}')
    TOTAL_RAM_GB=$((TOTAL_RAM / 1024 / 1024))
    NUM_JOBS=$((TOTAL_RAM_GB / 3))
    [ $NUM_JOBS -lt 1 ] && NUM_JOBS=1
    if command -v nproc &>/dev/null; then
        MAX_JOBS=$(nproc)
        [ $NUM_JOBS -gt $MAX_JOBS ] && NUM_JOBS=$MAX_JOBS
    fi
fi
echo "Compilando con $NUM_JOBS hilos en paralelo..."
echo ""

OS_ID=""
OS_LIKE=""
if [ -f /etc/os-release ]; then
    # shellcheck disable=SC1091
    source /etc/os-release
    OS_ID=${ID:-}
    OS_LIKE=${ID_LIKE:-}
fi

is_arch() {
    [[ "$OS_ID" == "arch" || "$OS_LIKE" == *"arch"* || "$OS_ID" == "manjaro" || "$OS_ID" == "endeavouros" || "$OS_ID" == "cachyos" ]]
}

is_debian() {
    [[ "$OS_ID" == "debian" || "$OS_LIKE" == *"debian"* || "$OS_ID" == "ubuntu" || "$OS_ID" == "linuxmint" ]]
}

is_fedora() {
    [[ "$OS_ID" == "fedora" || "$OS_LIKE" == *"rhel"* || "$OS_ID" == "centos" || "$OS_ID" == "opensuse"* ]]
}

update_dist_checksums() {
    mkdir -p dist
    shopt -s nullglob
    local candidates=(dist/*.pkg.tar.* dist/*.deb dist/*.rpm)
    local pkgs=()
    for f in "${candidates[@]}"; do
        if [ -f "$f" ] && [[ "$f" != *.sha256 ]]; then
            local base
            base="$(basename "$f")"
            pkgs+=("$base")
            (cd dist && sha256sum "$base" > "$base.sha256")
        fi
    done
    if [ ${#pkgs[@]} -gt 0 ]; then
        (cd dist && sha256sum "${pkgs[@]}" > SHA256SUMS)
    fi
    shopt -u nullglob
}

publish_github_release() {
    local rel_ver="${PKGBUILD_VER:-}"
    if [ -z "$rel_ver" ] && [ -f "CMakeLists.txt" ]; then
        rel_ver=$(grep -E "project\(kuteditor VERSION " CMakeLists.txt | sed -E 's/.*VERSION ([0-9.]+).*/\1/')
    fi
    if [ -z "$rel_ver" ]; then
        echo "Advertencia: No se pudo determinar la versión para publicar en GitHub."
        return 0
    fi

    if ! command -v gh &>/dev/null; then
        echo "Nota: Instala GitHub CLI ('gh') si deseas publicar la Release automáticamente."
        return 0
    fi
    if ! gh auth status &>/dev/null; then
        echo "Nota: Inicia sesión con 'gh auth login' para publicar la Release en GitHub."
        return 0
    fi

    local tag="v$rel_ver"
    local repo="ernestoacostame/kuteditor"
    echo ""
    read -r -p "¿Publicar/actualizar la Release $tag en GitHub ($repo)? [s/N]: " pub_rel
    if [[ ! "$pub_rel" =~ ^[SsYy]$ ]]; then
        return 0
    fi

    shopt -s nullglob
    local assets=(dist/*)
    shopt -u nullglob
    if [ ${#assets[@]} -eq 0 ]; then
        echo "No hay archivos en dist/ para subir."
        return 1
    fi

    if gh release view "$tag" -R "$repo" &>/dev/null; then
        echo "La Release $tag ya existe. Subiendo/actualizando archivos de dist/..."
        gh release upload "$tag" "${assets[@]}" --clobber -R "$repo"
    else
        echo "Escribe las notas para la Release $tag (deja vacío y pulsa Enter para generarlas automáticamente):"
        read -r -p "> " rel_notes
        echo "Creando Release $tag en GitHub..."
        if [ -n "$rel_notes" ]; then
            gh release create "$tag" "${assets[@]}" -R "$repo" --title "KutEditor $tag" --notes "$rel_notes"
        else
            gh release create "$tag" "${assets[@]}" -R "$repo" --title "KutEditor $tag" --generate-notes
        fi
    fi
}

if is_arch; then
    echo "Detectado Arch Linux. Empaquetando para producción con makepkg (sin instalar)..."
    if [ ! -f "PKGBUILD" ]; then
        echo "Error: PKGBUILD no encontrado."
        exit 1
    fi

    # Guardar copia de PKGBUILD para restaurarla al terminar
    PKGBUILD_BAK="$(mktemp)"
    cp PKGBUILD "$PKGBUILD_BAK"
    cleanup_pkgbuild() {
        if [ -f "${PKGBUILD_BAK:-}" ]; then
            cp "$PKGBUILD_BAK" PKGBUILD
            rm -f "$PKGBUILD_BAK"
        fi
    }
    trap cleanup_pkgbuild EXIT

    sed -i "s/-DHAVE_WHISPER=[A-Z]*/-DHAVE_WHISPER=$OPT_WHISPER/" PKGBUILD
    if grep -q "DHAVE_KUTPOD" PKGBUILD; then
        sed -i "s/-DHAVE_KUTPOD=[A-Z]*/-DHAVE_KUTPOD=$OPT_KUTPOD/" PKGBUILD
    else
        sed -i "s/-DHAVE_WHISPER=$OPT_WHISPER/-DHAVE_WHISPER=$OPT_WHISPER \\\\\n        -DHAVE_KUTPOD=$OPT_KUTPOD/" PKGBUILD
    fi

    rm -rf pkg/ src/build/ build/ *.pkg.tar.*

    MAKEFLAGS="-j$NUM_JOBS" makepkg -sf --noconfirm
    status=$?

    if [ $status -eq 0 ]; then
        rm -rf dist && mkdir -p dist
        shopt -s nullglob
        for pkgfile in *.pkg.tar.*; do
            if [ -f "$pkgfile" ]; then
                mv -f "$pkgfile" dist/
            fi
        done
        shopt -u nullglob
        update_dist_checksums
        rm -rf src/build/ build/ pkg/
        echo ""
        echo "¡Paquete de producción generado en: $SCRIPT_DIR/dist/!"
        ls -lh dist/
        publish_github_release
    else
        echo "Error al empaquetar para Arch Linux."
        exit $status
    fi
else
    rm -rf build/kuteditor_autogen build/CMakeFiles/kuteditor.dir/kuteditor_autogen

    cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DHAVE_WHISPER=$OPT_WHISPER -DHAVE_KUTPOD=$OPT_KUTPOD || exit 1
    cmake --build build -j "$NUM_JOBS" || exit 1

    if is_debian; then
        echo "Detectado Debian/Ubuntu. Empaquetando DEB de producción..."
        (cd build && cpack -G DEB) || exit 1
        rm -rf dist && mkdir -p dist
        mv -f build/kuteditor-*.deb dist/ 2>/dev/null || true
        update_dist_checksums
        echo "¡Paquete DEB de producción guardado en: $SCRIPT_DIR/dist/!"
        ls -lh dist/
        publish_github_release
    elif is_fedora; then
        echo "Detectado Fedora/RedHat. Empaquetando RPM de producción..."
        (cd build && cpack -G RPM) || exit 1
        rm -rf dist && mkdir -p dist
        mv -f build/kuteditor-*.rpm dist/ 2>/dev/null || true
        update_dist_checksums
        echo "¡Paquete RPM de producción guardado en: $SCRIPT_DIR/dist/!"
        ls -lh dist/
        publish_github_release
    else
        echo "¡Compilación de producción completada en ./build/kuteditor!"
    fi
fi
