use crate::ui;

pub struct CreditItem {
    pub name: &'static str,
    pub role: &'static str,
    pub url: &'static str,
    pub description: &'static str,
}

pub const UPSTREAM_AUTHORS: &[CreditItem] = &[
    CreditItem {
        name: "Swwapys",
        role: "Creator & Core Engine Architect",
        url: "https://github.com/swwayps",
        description: "Creator of SLSsteam, Lumen, CloudRedirect, and LuaTools.",
    },
    CreditItem {
        name: "niwia",
        role: "Creator of SLS-AH (SLSah)",
        url: "https://github.com/niwia/SLSah",
        description: "Pioneered Steam achievement schema extraction algorithms and Binary VDF encoding.",
    },
    CreditItem {
        name: "Rafie-kun",
        role: "Upstream Maintainer & Contributor",
        url: "https://github.com/Rafie-kun",
        description: "Upstream maintenance and continuous community contributions.",
    },
];

pub const ECOSYSTEM_PROJECTS: &[CreditItem] = &[CreditItem {
    name: "GreenVapor Linux",
    role: "Proton Subsystem & Linux Ecosystem Research",
    url: "https://github.com/vaporgreen/greenvapor-linux",
    description: "Pioneered research into Proton proxy DLL overrides (WINEDLLOVERRIDES) and Unreal Engine 4/5 shipping executable redirection.",
}];

pub const COMMUNITY_TESTERS: &[&str] = &["@orbit", "@lele", "@re_no_one", "@water", "@nightmare"];

pub fn print_credits() {
    ui::header("Upstream Authors & Community Credits");

    println!("   {}Upstream Creators & Core Components:{}", ui::BOLD, ui::RESET);
    for a in UPSTREAM_AUTHORS {
        println!(
            "    • {}{:<12}{} {}({}){}\n      {}{}{}",
            ui::CYAN, a.name, ui::RESET, ui::SUBTEXT, a.role, ui::RESET, ui::MUTED, a.description, ui::RESET
        );
    }
    println!();

    println!("   {}Research & Linux Gaming Ecosystem:{}", ui::BOLD, ui::RESET);
    for p in ECOSYSTEM_PROJECTS {
        println!(
            "    • {}{:<18}{} {}<{}>{}\n      {}{}{}",
            ui::GREEN, p.name, ui::RESET, ui::SUBTEXT, p.url, ui::RESET, ui::MUTED, p.description, ui::RESET
        );
    }
    println!();

    println!("   {}Community Testers Roll of Honor:{}", ui::BOLD, ui::RESET);
    print!(
        "    {}Special thanks to the dedicated testers who helped test and verify stm:{}\n    ",
        ui::SUBTEXT, ui::RESET
    );
    for (i, tester) in COMMUNITY_TESTERS.iter().enumerate() {
        if i > 0 {
            print!("  {}•{}  ", ui::SUBTEXT, ui::RESET);
        }
        print!("{}{tester}{}", ui::MAUVE, ui::RESET);
    }
    println!("\n");

    ui::footer();
}

#[allow(dead_code)]
pub fn credits_text() -> String {
    let mut res = String::new();
    res.push_str("==============================================================================\n");
    res.push_str("  Upstream Authors & Community Credits\n");
    res.push_str("==============================================================================\n\n");

    res.push_str("[Upstream Creators & Core Components]\n");
    for a in UPSTREAM_AUTHORS {
        res.push_str(&format!(" - {} ({}): {} [{}]\n", a.name, a.role, a.description, a.url));
    }
    res.push_str("\n[Research & Linux Ecosystem]\n");
    for p in ECOSYSTEM_PROJECTS {
        res.push_str(&format!(" - {}: {} [{}]\n", p.name, p.description, p.url));
    }
    res.push_str("\n[Community Testers Roll of Honor]\n");
    for t in COMMUNITY_TESTERS {
        res.push_str(&format!(" - {t}\n"));
    }
    res
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn credits_text_includes_authors_and_testers() {
        let text = credits_text();
        assert!(text.contains("Swwapys"));
        assert!(text.contains("niwia"));
        assert!(text.contains("Rafie-kun"));
        assert!(text.contains("GreenVapor Linux"));
        assert!(text.contains("@orbit"));
    }
}
