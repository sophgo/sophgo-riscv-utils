# Cross-package pcie-topo on an x86-64 RPM host without Fedora systemd macros.
# Invoke with _sourcedir pointing at the source checkout.
#
# Host prerequisite (Ubuntu 22.04 rpm 4.17): /etc/rpmrc must contain
#   buildarch_compat:   x86_64: noarch riscv64
# otherwise rpmbuild --target riscv64 aborts with "No compatible
# architectures found for build" before %build runs.
%global __os_install_post %{nil}

Name:           pcie-topo
Version:        0.1.0
Release:        1%{?dist}
Summary:        PCIe topology reporter for the SG2042 BMC
# License: no upstream license file; pcie-topo links linux/ipmi.h and runs on a
# Linux host. GPLv2+ is used pending mentor confirmation.
License:        GPLv2+
BuildArch:      riscv64

%description
Collect the PCIe topology from sysfs and send it to the BMC over IPMI KCS.
The service is enabled during installation so it starts at boot.

%build
# Build a clean tree in the normal RPM build directory. In particular, a
# pre-existing build-riscv64 must never let a wrong CC look successful.
rm -rf %{_builddir}/%{name}-%{version}
mkdir -p %{_builddir}/%{name}-%{version}
cp -a %{_sourcedir}/Makefile %{_sourcedir}/pcie-topo.c \
      %{_sourcedir}/tests.h %{_sourcedir}/pcie-topo.service \
      %{_builddir}/%{name}-%{version}/
cd %{_builddir}/%{name}-%{version}
make CC="${PCIE_TOPO_CC:-riscv64-linux-gnu-gcc}" cross
binary_type="$(file build-riscv64/pcie-topo)"
printf '%s\n' "$binary_type"
case "$binary_type" in
    *RISC-V*) ;;
    *) echo "ERROR: cross build did not produce a RISC-V binary" >&2; exit 1 ;;
esac
case "$binary_type" in
    *statically\ linked*) ;;
    *) echo "ERROR: cross build did not produce a statically linked binary" >&2; exit 1 ;;
esac

%install
rm -rf %{buildroot}
install -D -m 0755 %{_builddir}/%{name}-%{version}/build-riscv64/pcie-topo \
    %{buildroot}/usr/bin/pcie-topo
install -D -m 0644 %{_builddir}/%{name}-%{version}/pcie-topo.service \
    %{buildroot}/usr/lib/systemd/system/pcie-topo.service
install -d -m 0755 %{buildroot}/usr/lib/modules-load.d
printf 'ipmi_si\n' > %{buildroot}/usr/lib/modules-load.d/pcie-topo.conf
chmod 0644 %{buildroot}/usr/lib/modules-load.d/pcie-topo.conf

%post
if [ $1 -eq 1 ]; then /usr/bin/systemctl enable pcie-topo.service; fi

%preun
if [ $1 -eq 0 ]; then /usr/bin/systemctl disable --now pcie-topo.service || true; fi

%files
%defattr(-,root,root,-)
/usr/bin/pcie-topo
/usr/lib/systemd/system/pcie-topo.service
/usr/lib/modules-load.d/pcie-topo.conf

%changelog
* Mon Nov 30 2026 sunwenxiang <wenxiang.sun@sophgo.vip> - 0.1.0-1
- Initial RISC-V package with offline systemd enablement.
