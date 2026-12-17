Name:        db2delta
Version:     %{version}
Release:     %{pkg_release}%{?dist}
Summary:     Zero-dependency DB2 schema migration tool
License:     MIT
BuildArch:   x86_64
AutoReqProv: no
Recommends:  bash-completion
# musl static binaries don't carry a GNU build-id section
%global _missing_build_ids_terminate_build 0
# ship libstaticdb2.a exactly as built and tested (the default step would strip it)
%global __brp_strip_static_archive %{nil}

%description
db2delta is a statically-compiled, zero-dependency DB2 schema migration
tool. No Java, no XML, no DB2 client libraries required. Ships as a
single static musl binary.

Apply versioned SQL changesets to a DB2 database, track applied changes
in a changelog table, and validate results — all from a single binary.

Also installs libstaticdb2.a and its headers (/usr/lib, /usr/include/staticdb2) so other projects can link the
DB2 client statically: musl-gcc -static prog.c /usr/lib/libstaticdb2.a -lm

%install
mkdir -p %{buildroot}%{_bindir}
mkdir -p %{buildroot}%{_sysconfdir}/bash_completion.d
mkdir -p %{buildroot}%{_mandir}/man1
mkdir -p %{buildroot}/usr/lib %{buildroot}/usr/include/staticdb2
install -m 0755 %{srcdir}/db2delta \
                %{buildroot}%{_bindir}/db2delta
install -m 0644 %{projdir}/completions/db2delta.bash \
                %{buildroot}%{_sysconfdir}/bash_completion.d/db2delta
install -m 0644 %{srcdir}/db2delta.1.gz \
                %{buildroot}%{_mandir}/man1/db2delta.1.gz
install -m 0644 %{libroot}/target/libstaticdb2.a %{buildroot}/usr/lib/libstaticdb2.a
install -m 0644 %{libroot}/include/staticdb2/sdb2.h %{buildroot}/usr/include/staticdb2/sdb2.h
install -m 0644 %{libroot}/include/staticdb2/sql.h  %{buildroot}/usr/include/staticdb2/sql.h

%files
%{_bindir}/db2delta
%{_sysconfdir}/bash_completion.d/db2delta
%{_mandir}/man1/db2delta.1.gz
/usr/lib/libstaticdb2.a
/usr/include/staticdb2/sdb2.h
/usr/include/staticdb2/sql.h

%changelog
* Thu Jul 10 2025 Build System <build@localhost> - %{version}-1
- Automated package build
