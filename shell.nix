# NixOS / nix users: `nix-shell` then `make && make check`.
{ pkgs ? import <nixpkgs> { } }:

pkgs.mkShell {
  packages = with pkgs; [
    gcc
    gnumake
    cmake
    pkg-config
    curl.dev
    ncurses
    python3
  ];
}
