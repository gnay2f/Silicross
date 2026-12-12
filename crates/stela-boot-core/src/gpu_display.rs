//! Associate a DRM primary node with its bound GPU before reading connectors.
use stela_driver_base::bus::pci::Address;

/// The GPU's only primary minor, using the full PCI address from DRM.
pub fn primary_minor(gpu: Address, nodes: &[(Address, u32)]) -> Option<u32> {
    let mut matching = nodes.iter().filter(|(address, _)| *address == gpu);
    let &(_, minor) = matching.next()?;
    matching.next().is_none().then_some(minor)
}

/// DRM's master can return a PCI bus ID or the bare device name.
pub fn pci_address(name: &str) -> Option<Address> {
    Address::parse(name.strip_prefix("pci:").unwrap_or(name))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn phoenix2_uses_its_address_even_when_the_primary_numbers_are_reordered() {
        let phoenix2 = pci_address("pci:0000:09:00.0").unwrap();
        let other_segment = pci_address("0001:09:00.0").unwrap();
        let other_gpu = pci_address("pci:0000:08:00.0").unwrap();
        let nodes = [(other_segment, 0), (other_gpu, 1), (phoenix2, 2)];
        assert_eq!(primary_minor(phoenix2, &nodes), Some(2));
        assert_eq!(primary_minor(other_segment, &nodes), Some(0));
        assert_eq!(primary_minor(phoenix2, &nodes[..2]), None);
        assert_eq!(pci_address("platform:panel"), None);
        assert_eq!(pci_address("pci:09:00.0"), None);
    }

    #[test]
    fn duplicate_primary_nodes_are_refused() {
        let phoenix2 = pci_address("0000:09:00.0").unwrap();
        assert_eq!(
            primary_minor(phoenix2, &[(phoenix2, 0), (phoenix2, 1)]),
            None
        );
    }
}
